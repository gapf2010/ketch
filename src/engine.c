/* engine.c - connections, listings, transfers and deletes, shared by the GTK
 * and terminal front ends.
 *
 * Threading: each connection owns two worker threads, each with its own
 * server session, so browsing keeps working during a transfer:
 *   browse thread - directory listings, folder expansion and deletes
 *   xfer thread   - one file at a time, fed by engine_transfer()
 * Workers never touch the interface. They hand each result to the main loop
 * with post(), where it reaches EngineUI.message. Questions for the user (host
 * keys, passwords) block the asking worker until the main thread answers.
 */
#include "engine.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef HAVE_SFTP
#include <libssh2.h>
#endif

#define BROWSE_KEEPALIVE_SECS 45
#define XFER_IDLE_SECS 20
#define PROGRESS_INTERVAL_US 150000

typedef enum { JOB_LIST, JOB_EXPAND, JOB_DELETE, JOB_QUIT } JobKind;

typedef struct {
    JobKind kind;
    gboolean upload;
    char *src, *dst;
    GPtrArray *items;         /* JOB_DELETE: Entries named by full path */
} Job;

typedef struct {
    GMutex lock;
    GCond cond;
    gboolean answered, accepted;
    const char *host, *fingerprint;
    int port;
} HostPrompt;

typedef struct {
    GMutex lock;
    GCond cond;
    gboolean answered;
    const char *title, *text;
    char *secret;
} PassPrompt;

static const EngineUI *ui;

/* -- small helpers -------------------------------------------------- */

char *path_join(const char *dir, const char *name)
{
    size_t n = strlen(dir);
    if (n && dir[n - 1] == '/')
        return g_strconcat(dir, name, NULL);
    return g_strconcat(dir, "/", name, NULL);
}

char *path_parent(const char *path)
{
    return g_path_get_dirname(path);
}

void secret_free(gpointer p)
{
    if (p) {
        memset(p, 0, strlen(p));
        g_free(p);
    }
}

Conn *conn_ref(Conn *c)
{
    g_atomic_int_inc(&c->refs);
    return c;
}

void conn_unref(Conn *c)
{
    if (!g_atomic_int_dec_and_test(&c->refs))
        return;
    secret_free(c->info.pass);
    g_hash_table_destroy(c->secrets);
    g_free(c->info.key_path);
    g_mutex_clear(&c->pass_lock);
    g_free(c->info.host);
    g_free(c->info.user);
    g_async_queue_unref(c->browse_q);
    g_async_queue_unref(c->xfer_q);
    g_free(c);
}

static void msg_free(Msg *m)
{
    if (m->conn)
        conn_unref(m->conn);
    g_free(m->path);
    g_free(m->text);
    g_free(m->local);
    g_free(m->remote);
    if (m->entries)
        g_ptr_array_unref(m->entries);
    g_free(m);
}

static Job *job_new(JobKind kind, gboolean upload, const char *src,
                    const char *dst)
{
    Job *j = g_new0(Job, 1);
    j->kind = kind;
    j->upload = upload;
    j->src = g_strdup(src);
    j->dst = g_strdup(dst);
    return j;
}

static void job_free(Job *j)
{
    g_free(j->src);
    g_free(j->dst);
    if (j->items)
        g_ptr_array_unref(j->items);
    g_free(j);
}

gint entry_cmp(gconstpointer pa, gconstpointer pb)
{
    const Entry *a = *(Entry *const *)pa, *b = *(Entry *const *)pb;
    if (a->is_dir != b->is_dir)
        return a->is_dir ? -1 : 1;
    return g_utf8_collate(a->name, b->name);
}

/* Skips an ftp:// or sftp:// prefix, which also decides the protocol. */
const char *engine_strip_scheme(const char *host, Protocol *proto)
{
    if (g_str_has_prefix(host, "sftp://")) {
        *proto = PROTO_SFTP;
        return host + 7;
    }
    if (g_str_has_prefix(host, "ftp://")) {
        *proto = PROTO_FTP;
        return host + 6;
    }
    return host;
}

/* -- messages from workers ------------------------------------------ */

static gboolean msg_idle(gpointer data)
{
    Msg *m = data;

    ui->message(m);
    msg_free(m);
    return G_SOURCE_REMOVE;
}

static gboolean log_idle(gpointer data)
{
    ui->log(data);
    g_free(data);
    return G_SOURCE_REMOVE;
}

void log_post(const char *msg, void *ud)
{
    (void)ud;
    g_idle_add(log_idle, g_strdup(msg));
}

static void post(Msg *m, Conn *c)
{
    m->conn = conn_ref(c);
    g_idle_add(msg_idle, m);
}

/* -- questions for the user (asked from a worker, answered on the main
 * thread) ---------------------------------------------------------- */

static gboolean hostkey_idle(gpointer data)
{
    HostPrompt *hp = data;
    gboolean ok = ui->confirm_hostkey(hp->host, hp->port, hp->fingerprint);

    g_mutex_lock(&hp->lock);
    hp->accepted = ok;
    hp->answered = TRUE;
    g_cond_signal(&hp->cond);
    g_mutex_unlock(&hp->lock);
    return G_SOURCE_REMOVE;
}

static gboolean hostkey_ask(const char *host, int port, const char *fingerprint,
                            void *ud)
{
    HostPrompt hp;

    (void)ud;
    memset(&hp, 0, sizeof hp);
    g_mutex_init(&hp.lock);
    g_cond_init(&hp.cond);
    hp.host = host;
    hp.port = port;
    hp.fingerprint = fingerprint;

    g_idle_add(hostkey_idle, &hp);
    g_mutex_lock(&hp.lock);
    while (!hp.answered)
        g_cond_wait(&hp.cond, &hp.lock);
    g_mutex_unlock(&hp.lock);

    g_cond_clear(&hp.cond);
    g_mutex_clear(&hp.lock);
    return hp.accepted;
}

static gboolean pass_idle(gpointer data)
{
    PassPrompt *pp = data;
    char *secret = ui->ask_secret(pp->title, pp->text);

    g_mutex_lock(&pp->lock);
    pp->secret = secret;
    pp->answered = TRUE;
    g_cond_signal(&pp->cond);
    g_mutex_unlock(&pp->lock);
    return G_SOURCE_REMOVE;
}

#define PASSWORD_SLOT "\001password"

/* Secrets are remembered for the life of the connection only, because the
 * transfer session and any reconnect need them again. The lock also keeps the
 * two sessions from asking at the same time. */
static char *ask_secret(Conn *c, const char *slot, gboolean retry,
                        const char *title, const char *text)
{
    PassPrompt pp;
    char *cached;

    g_mutex_lock(&c->pass_lock);
    cached = retry ? NULL : g_hash_table_lookup(c->secrets, slot);
    if (cached) {
        cached = g_strdup(cached);
        g_mutex_unlock(&c->pass_lock);
        return cached;
    }
    memset(&pp, 0, sizeof pp);
    g_mutex_init(&pp.lock);
    g_cond_init(&pp.cond);
    pp.title = title;
    pp.text = text;

    g_idle_add(pass_idle, &pp);
    g_mutex_lock(&pp.lock);
    while (!pp.answered)
        g_cond_wait(&pp.cond, &pp.lock);
    g_mutex_unlock(&pp.lock);
    g_cond_clear(&pp.cond);
    g_mutex_clear(&pp.lock);

    if (pp.secret)
        g_hash_table_replace(c->secrets, g_strdup(slot), g_strdup(pp.secret));
    else
        g_hash_table_remove(c->secrets, slot);
    g_mutex_unlock(&c->pass_lock);
    return pp.secret;
}

static char *passphrase_ask(const char *path, gboolean retry, void *ud)
{
    char *text = g_strdup_printf("%sEnter the passphrase for\n%s",
                                 retry ? "Wrong passphrase. " : "", path);
    char *secret = ask_secret(ud, path, retry, "Private key passphrase", text);

    g_free(text);
    return secret;
}

static char *password_ask(const char *host, const char *user, gboolean retry,
                          void *ud)
{
    Conn *c = ud;
    char *text = g_strdup_printf("%sEnter the password for %s on %s%s",
        retry ? "Wrong password. " : "", user, host,
        c->info.proto == PROTO_FTP
            ? "\n\nPlain FTP sends it unencrypted." : "");
    char *secret = ask_secret(c, PASSWORD_SLOT, retry, "Password", text);

    g_free(text);
    return secret;
}

static Session *open_session(Conn *c, char **err)
{
    SessionCallbacks cb = { hostkey_ask, passphrase_ask, password_ask, c };
    return session_open(&c->info, log_post, &cb, err);
}

/* -- browse thread -------------------------------------------------- */

static void post_item(Conn *c, gboolean upload, const char *local,
                      const char *remote, guint64 size)
{
    Msg *m = g_new0(Msg, 1);
    m->kind = M_ADD_ITEM;
    m->upload = upload;
    m->local = g_strdup(local);
    m->remote = g_strdup(remote);
    m->size = size;
    post(m, c);
}

static void expand_local(Conn *c, const char *src, const char *dst, int depth)
{
    GDir *dir;
    const char *name;

    if (depth > MAX_DEPTH || !(dir = g_dir_open(src, 0, NULL)))
        return;
    while ((name = g_dir_read_name(dir)) && !g_atomic_int_get(&c->stop)) {
        char *s = path_join(src, name), *d = path_join(dst, name);
        GStatBuf st;

        /* lstat: never follow a symlink into a loop. */
        if (g_lstat(s, &st) == 0) {
            if (S_ISDIR(st.st_mode))
                expand_local(c, s, d, depth + 1);
            else if (S_ISREG(st.st_mode))
                post_item(c, TRUE, s, d, (guint64)st.st_size);
        }
        g_free(s);
        g_free(d);
    }
    g_dir_close(dir);
}

static void expand_remote(Conn *c, Session *s, const char *src, const char *dst,
                          int depth)
{
    GPtrArray *list;
    char *err = NULL;

    if (depth > MAX_DEPTH || g_atomic_int_get(&c->stop))
        return;
    list = s->ops->list(s, src, &err);
    if (!list) {
        session_logf(s, "Cannot read %s: %s", src, err);
        g_free(err);
        return;
    }
    for (guint i = 0; i < list->len; i++) {
        Entry *e = list->pdata[i];
        char *r = path_join(src, e->name), *l = path_join(dst, e->name);

        if (e->is_dir && !e->is_link)
            expand_remote(c, s, r, l, depth + 1);
        else if (!e->is_dir)
            post_item(c, FALSE, l, r, e->size);
        else
            session_logf(s, "Skipping linked folder %s", r);
        g_free(r);
        g_free(l);
    }
    g_ptr_array_unref(list);
}

/* -- deleting ------------------------------------------------------- */

static void delete_error(const char *path, const char *why, guint *errors)
{
    char *t = g_strdup_printf("Cannot delete %s: %s", path, why);
    log_post(t, NULL);
    g_free(t);
    (*errors)++;
}

static void post_deleted(Conn *c, guint total, guint errors)
{
    Msg *m = g_new0(Msg, 1);

    m->kind = M_DELETED;
    m->ok = errors == 0;
    m->text = errors
        ? g_strdup_printf("Delete finished with %u error(s); anything that "
                          "failed is still there.", errors)
        : g_strdup_printf("Deleted %u item(s).", total);
    if (c)
        post(m, c);
    else
        g_idle_add(msg_idle, m);
}

/* Links are removed as links: lstat() and a check of is_link are what stop a
 * delete from following one out of the selected folder. */
static void delete_local(const char *path, int depth, guint *errors)
{
    GStatBuf st;

    if (g_lstat(path, &st) != 0) {
        delete_error(path, g_strerror(errno), errors);
    } else if (!S_ISDIR(st.st_mode)) {
        if (g_unlink(path) != 0)
            delete_error(path, g_strerror(errno), errors);
    } else if (depth > MAX_DEPTH) {
        delete_error(path, "folders are nested too deeply", errors);
    } else {
        GError *e = NULL;
        GDir *dir = g_dir_open(path, 0, &e);
        const char *name;

        if (!dir) {
            delete_error(path, e->message, errors);
            g_error_free(e);
            return;
        }
        while ((name = g_dir_read_name(dir))) {
            char *child = path_join(path, name);
            delete_local(child, depth + 1, errors);
            g_free(child);
        }
        g_dir_close(dir);
        if (g_rmdir(path) != 0)
            delete_error(path, g_strerror(errno), errors);
    }
}

static gpointer delete_local_thread(gpointer data)
{
    GPtrArray *items = data;
    guint errors = 0;

    for (guint i = 0; i < items->len; i++)
        delete_local(((Entry *)items->pdata[i])->name, 0, &errors);
    post_deleted(NULL, items->len, errors);
    g_ptr_array_unref(items);
    return NULL;
}

static void delete_remote(Conn *c, Session *s, const char *path, gboolean is_dir,
                          gboolean is_link, int depth, guint *errors)
{
    char *err = NULL;
    gboolean ok;

    if (s->dead || g_atomic_int_get(&c->stop)) {
        delete_error(path, "connection closed", errors);
        return;
    }
    if (is_dir && !is_link) {
        GPtrArray *list;

        if (depth > MAX_DEPTH) {
            delete_error(path, "folders are nested too deeply", errors);
            return;
        }
        list = s->ops->list(s, path, &err);
        if (!list) {
            delete_error(path, err, errors);
            g_free(err);
            return;
        }
        for (guint i = 0; i < list->len; i++) {
            Entry *e = list->pdata[i];
            char *child = path_join(path, e->name);
            delete_remote(c, s, child, e->is_dir, e->is_link, depth + 1, errors);
            g_free(child);
        }
        g_ptr_array_unref(list);
        ok = s->ops->remove_dir(s, path, &err);
    } else {
        ok = s->ops->remove_file(s, path, &err);
    }
    if (!ok) {
        delete_error(path, err, errors);
        g_free(err);
    }
}

static gpointer browse_thread(gpointer data)
{
    Conn *c = data;
    char *err = NULL;
    Session *s = open_session(c, &err);
    Msg *m = g_new0(Msg, 1);

    if (!s) {
        m->kind = M_CONNECT_FAILED;
        m->text = err;
        post(m, c);
        conn_unref(c);
        return NULL;
    }
    m->kind = M_CONNECTED;
    m->path = g_strdup(s->home);
    post(m, c);

    for (;;) {
        Job *j = g_async_queue_timeout_pop(c->browse_q,
                                           BROWSE_KEEPALIVE_SECS * G_USEC_PER_SEC);
        if (!j) {
            if (g_atomic_int_get(&c->stop) || !s->ops->ping(s))
                s->dead = TRUE;
            if (s->dead) {
                s->ops->close(s);
                err = NULL;
                s = g_atomic_int_get(&c->stop) ? NULL
                    : open_session(c, &err);
                g_free(err);
                if (!s)
                    break;
            }
            continue;
        }
        if (j->kind == JOB_QUIT) {
            job_free(j);
            break;
        }
        if (s->dead) {          /* the server dropped us: reconnect once */
            s->ops->close(s);
            err = NULL;
            s = open_session(c, &err);
            if (!s) {
                m = g_new0(Msg, 1);
                m->kind = M_LIST_FAILED;
                m->path = g_strdup(j->src);
                m->text = err;
                post(m, c);
                job_free(j);
                break;
            }
        }
        if (j->kind == JOB_LIST) {
            GPtrArray *list;
            err = NULL;
            list = s->ops->list(s, j->src, &err);
            if (!list && s->dead) {
                s->ops->close(s);
                g_free(err);
                err = NULL;
                s = open_session(c, &err);
                if (s)
                    list = s->ops->list(s, j->src, &err);
            }
            m = g_new0(Msg, 1);
            m->path = g_strdup(j->src);
            if (list) {
                m->kind = M_LISTED;
                m->entries = list;
            } else {
                m->kind = M_LIST_FAILED;
                m->text = err;
            }
            post(m, c);
            if (!s) {
                job_free(j);
                break;
            }
        } else if (j->kind == JOB_DELETE) {
            guint errors = 0;
            for (guint i = 0; i < j->items->len; i++) {
                Entry *e = j->items->pdata[i];
                delete_remote(c, s, e->name, e->is_dir, e->is_link, 0, &errors);
            }
            post_deleted(c, j->items->len, errors);
        } else if (j->upload) {
            expand_local(c, j->src, j->dst, 0);
        } else {
            expand_remote(c, s, j->src, j->dst, 0);
        }
        job_free(j);
    }
    if (s)
        s->ops->close(s);
    if (!g_atomic_int_get(&c->stop)) {   /* gave up: tell the UI */
        m = g_new0(Msg, 1);
        m->kind = M_CONNECT_FAILED;
        m->text = g_strdup("Connection to the server was lost");
        post(m, c);
    }
    conn_unref(c);
    return NULL;
}

/* -- transfer thread ------------------------------------------------ */

/* An "all" answer, kept on the main thread until the queue empties. */
static Overwrite overwrite_rule = OW_OVERWRITE;
static gboolean overwrite_rule_set;

typedef struct {
    GMutex lock;
    GCond cond;
    gboolean answered, overwrite;
    const QItem *item;
    guint64 old_size, new_size;
    gint64 old_mtime, new_mtime;
} OverwritePrompt;

void engine_reset_overwrite(void)
{
    overwrite_rule_set = FALSE;
}

/* Runs on the main thread: decides from an earlier "all" answer if there is
 * one, otherwise asks. */
static gboolean overwrite_idle(gpointer data)
{
    OverwritePrompt *op = data;
    gboolean known = op->old_mtime && op->new_mtime;
    gboolean overwrite;

    if (overwrite_rule_set && overwrite_rule == OW_OVERWRITE_ALL)
        overwrite = TRUE;
    else if (overwrite_rule_set && overwrite_rule == OW_SKIP_ALL)
        overwrite = FALSE;
    else if (overwrite_rule_set && overwrite_rule == OW_NEWER_ALL && known)
        overwrite = op->new_mtime > op->old_mtime;
    else {
        /* With no dates to compare, "newer" can't decide: ask. */
        Overwrite a = ui->ask_overwrite(op->item, op->old_size, op->old_mtime,
                                        op->new_size, op->new_mtime);
        if (a == OW_OVERWRITE_ALL || a == OW_SKIP_ALL || a == OW_NEWER_ALL) {
            overwrite_rule = a;
            overwrite_rule_set = TRUE;
        }
        overwrite = a == OW_OVERWRITE || a == OW_OVERWRITE_ALL ||
                    (a == OW_NEWER_ALL &&
                     (!known || op->new_mtime > op->old_mtime));
    }

    g_mutex_lock(&op->lock);
    op->overwrite = overwrite;
    op->answered = TRUE;
    g_cond_signal(&op->cond);
    g_mutex_unlock(&op->lock);
    return G_SOURCE_REMOVE;
}

/* Checks q's destination. Returns FALSE when the user chose to skip it. */
static gboolean may_write(Session *s, QItem *q)
{
    OverwritePrompt op;
    guint64 old_size = 0, new_size = q->size;
    gint64 old_mtime = 0, new_mtime = 0;
    GStatBuf st;
    int exists;

    if (q->upload) {
        exists = s->ops->stat(s, q->remote, &old_size, &old_mtime);
        if (exists == 1 && g_stat(q->local, &st) == 0) {
            new_size = (guint64)st.st_size;
            new_mtime = st.st_mtime;
        }
    } else {
        exists = g_stat(q->local, &st) == 0 && !S_ISDIR(st.st_mode);
        if (exists) {
            old_size = (guint64)st.st_size;
            old_mtime = st.st_mtime;
            if (s->ops->stat(s, q->remote, &new_size, &new_mtime) != 1)
                new_size = q->size;
        }
    }
    if (exists != 1)            /* absent, or unknown: copy as before */
        return TRUE;

    memset(&op, 0, sizeof op);
    g_mutex_init(&op.lock);
    g_cond_init(&op.cond);
    op.item = q;
    op.old_size = old_size;
    op.old_mtime = old_mtime;
    op.new_size = new_size;
    op.new_mtime = new_mtime;

    g_idle_add(overwrite_idle, &op);
    g_mutex_lock(&op.lock);
    while (!op.answered)
        g_cond_wait(&op.cond, &op.lock);
    g_mutex_unlock(&op.lock);
    g_cond_clear(&op.cond);
    g_mutex_clear(&op.lock);
    return op.overwrite;
}

typedef struct {
    Conn *conn;
    QItem *item;
    gint64 last;
} Xfer;

static gboolean xfer_progress(guint64 done, void *ud)
{
    Xfer *x = ud;
    gint64 now = g_get_monotonic_time();

    if (g_atomic_int_get(&x->item->cancel) || g_atomic_int_get(&x->conn->stop))
        return FALSE;
    if (now - x->last >= PROGRESS_INTERVAL_US) {
        Msg *m = g_new0(Msg, 1);
        x->last = now;
        m->kind = M_PROGRESS;
        m->item = x->item;
        m->done = done;
        post(m, x->conn);
    }
    return TRUE;
}

static void make_remote_parents(Session *s, const char *remote)
{
    char *dir = path_parent(remote);
    char **parts = g_strsplit(dir, "/", -1);
    GString *cur = g_string_new(NULL);

    for (char **p = parts; *p; p++) {
        if (!**p)
            continue;
        g_string_append_c(cur, '/');
        g_string_append(cur, *p);
        s->ops->make_dir(s, cur->str);
    }
    g_string_free(cur, TRUE);
    g_strfreev(parts);
    g_free(dir);
}

/* Downloads land in "<name>.part" and are renamed only after success, so a
 * failed transfer never destroys an existing file. */
static gboolean do_download(Session *s, QItem *q, Xfer *x, char **err)
{
    char *dir = g_path_get_dirname(q->local);
    char *tmp = g_strconcat(q->local, ".part", NULL);
    gboolean ok;

    if (g_mkdir_with_parents(dir, 0755) != 0) {
        *err = g_strdup_printf("Cannot create %s", dir);
        g_free(dir);
        g_free(tmp);
        return FALSE;
    }
    ok = s->ops->download(s, q->remote, tmp, xfer_progress, x, err);
    if (ok && g_rename(tmp, q->local) != 0) {
        *err = g_strdup_printf("Cannot write %s", q->local);
        ok = FALSE;
    }
    if (!ok)
        g_unlink(tmp);
    g_free(dir);
    g_free(tmp);
    return ok;
}

static gpointer xfer_thread(gpointer data)
{
    Conn *c = data;
    Session *s = NULL;
    char *last_dir = NULL;

    for (;;) {
        QItem *q = g_async_queue_timeout_pop(c->xfer_q,
                                             XFER_IDLE_SECS * G_USEC_PER_SEC);
        Xfer x;
        Msg *m;
        char *err = NULL;
        gboolean ok = FALSE, conn_failed = FALSE, skipped = FALSE;

        if (!q) {               /* idle: free the server's connection slot */
            if (s) {
                s->ops->close(s);
                s = NULL;
                g_clear_pointer(&last_dir, g_free);
            }
            if (g_atomic_int_get(&c->stop))
                break;
            continue;
        }
        if (q == (QItem *)c)    /* quit marker */
            break;

        if (!s) {
            s = open_session(c, &err);
            conn_failed = s == NULL;
        }
        if (s) {
            x.conn = c;
            x.item = q;
            x.last = 0;
            skipped = !may_write(s, q);
            if (skipped) {
                session_logf(s, "Skipped %s: it already exists",
                             q->upload ? q->remote : q->local);
                ok = TRUE;
            } else {
                session_logf(s, "%s %s",
                             q->upload ? "Uploading" : "Downloading",
                             q->upload ? q->local : q->remote);
            }
            if (skipped) {
                /* nothing to transfer */
            } else if (q->upload) {
                char *dir = path_parent(q->remote);
                if (g_strcmp0(dir, last_dir)) {
                    make_remote_parents(s, q->remote);
                    g_free(last_dir);
                    last_dir = dir;
                } else {
                    g_free(dir);
                }
                ok = s->ops->upload(s, q->local, q->remote, xfer_progress, &x,
                                    &err);
            } else {
                ok = do_download(s, q, &x, &err);
            }
            /* After a cancel or broken stream the session state is unknown. */
            if (s->dead) {
                s->ops->close(s);
                s = NULL;
                g_clear_pointer(&last_dir, g_free);
            }
        }
        if (ok && !skipped)
            log_post(q->upload ? "Upload complete" : "Download complete", NULL);
        else if (!ok) {
            char *t = g_strdup_printf("Transfer %s (%s): %s",
                                      g_atomic_int_get(&q->cancel) ? "stopped"
                                                                   : "failed",
                                      q->upload ? q->local : q->remote, err);
            log_post(t, NULL);
            g_free(t);
        }
        g_free(err);
        m = g_new0(Msg, 1);
        m->kind = M_FINISHED;
        m->item = q;
        m->ok = ok;
        m->conn_failed = conn_failed;
        m->skipped = skipped;
        post(m, c);
    }
    if (s)
        s->ops->close(s);
    g_free(last_dir);
    conn_unref(c);
    return NULL;
}

/* -- public entry points (main thread) ----------------------------- */

Conn *engine_connect(Protocol proto, const char *host, int port,
                     const char *user, const char *key_path,
                     const char *password)
{
    Conn *c = g_new0(Conn, 1);

    c->refs = 3;                /* caller, browse thread, xfer thread */
    c->info.proto = proto;
    c->info.host = g_strdup(host);
    c->info.port = port;
    c->info.user = g_strdup(user ? user : "");
    c->info.key_path = key_path && *key_path ? g_strdup(key_path) : NULL;
    c->browse_q = g_async_queue_new();
    c->xfer_q = g_async_queue_new();
    g_mutex_init(&c->pass_lock);
    c->secrets = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                       secret_free);
    /* A typed password goes where a prompted one would, so a wrong one is
     * corrected once and the transfer session gets the right one. */
    if (password && *password)
        g_hash_table_replace(c->secrets, g_strdup(PASSWORD_SLOT),
                             g_strdup(password));
    g_thread_unref(g_thread_new("browse", browse_thread, c));
    g_thread_unref(g_thread_new("xfer", xfer_thread, c));
    return c;
}

void engine_disconnect(Conn *c)
{
    g_atomic_int_set(&c->stop, 1);
    g_async_queue_push(c->browse_q, job_new(JOB_QUIT, FALSE, NULL, NULL));
    g_async_queue_push(c->xfer_q, c);
    conn_unref(c);
}

void engine_list(Conn *c, const char *path)
{
    g_async_queue_push(c->browse_q, job_new(JOB_LIST, FALSE, path, NULL));
}

void engine_expand(Conn *c, gboolean upload, const char *src, const char *dst)
{
    g_async_queue_push(c->browse_q, job_new(JOB_EXPAND, upload, src, dst));
}

void engine_delete_remote(Conn *c, GPtrArray *items)
{
    Job *j = job_new(JOB_DELETE, FALSE, NULL, NULL);
    j->items = items;
    g_async_queue_push(c->browse_q, j);
}

void engine_delete_local(GPtrArray *items)
{
    g_thread_unref(g_thread_new("delete", delete_local_thread, items));
}

void engine_transfer(Conn *c, QItem *q)
{
    g_async_queue_push(c->xfer_q, q);
}

/* Moves settings from when this program was called Ferry, so that trusted host
 * keys stay trusted. */
static void migrate_config(void)
{
    char *old = g_build_filename(g_get_user_config_dir(), "ferry", NULL);
    char *cur = g_build_filename(g_get_user_config_dir(), "ketch", NULL);

    if (g_file_test(old, G_FILE_TEST_IS_DIR) &&
        !g_file_test(cur, G_FILE_TEST_EXISTS))
        g_rename(old, cur);
    g_free(old);
    g_free(cur);
}

gboolean engine_init(const EngineUI *callbacks)
{
    ui = callbacks;
    migrate_config();
#ifdef HAVE_SFTP
    if (libssh2_init(0) != 0) {
        g_printerr("libssh2_init failed\n");
        return FALSE;
    }
#endif
    return TRUE;
}

void engine_exit(void)
{
#ifdef HAVE_SFTP
    libssh2_exit();
#endif
}
