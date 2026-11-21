/* main.c - Ketch: a small FTP/SFTP client for GTK 3.
 *
 * Threading: everything touching GTK or the transfer queue runs on the main
 * thread. Each connection owns two worker threads, each with its own server
 * session, so browsing keeps working during a transfer:
 *   browse thread - directory listings and folder expansion
 *   xfer thread   - one file at a time, fed by queue_pump()
 * Workers report back only through post(), which hands a Msg to the main loop.
 */
#include "connections.h"
#include "icon_data.h"
#include "proto.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <gtk/gtk.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef HAVE_SFTP
#include <libssh2.h>
#endif

#define MAX_LOG_LINES 5000
#define MAX_DEPTH 64
#define BROWSE_KEEPALIVE_SECS 45
#define XFER_IDLE_SECS 20
#define PROGRESS_INTERVAL_US 150000
#define DND_TARGET "application/x-ketch-files"

enum { F_ICON, F_NAME, F_SIZE, F_DATE, F_IS_DIR, F_BYTES, F_IS_LINK, F_N };
enum { Q_DIR, Q_LOCAL, Q_REMOTE, Q_SIZE, Q_PCT, Q_STATUS, Q_ITEM, Q_N };
enum { TARGET_FILES, TARGET_URIS };

typedef enum { ST_PENDING, ST_ACTIVE, ST_DONE, ST_FAILED, ST_CANCELLED } State;

typedef struct {
    gboolean upload;
    char *local, *remote;
    guint64 size;
    State state;
    gint cancel;              /* atomic */
    gboolean requeue;         /* back to pending when the worker finishes */
    gboolean remove_when_done;
    GtkTreeRowReference *row;
} QItem;

typedef enum { JOB_LIST, JOB_EXPAND, JOB_DELETE, JOB_QUIT } JobKind;

typedef struct {
    JobKind kind;
    gboolean upload;
    char *src, *dst;
    GPtrArray *items;         /* JOB_DELETE: Entries named by full path */
} Job;

typedef struct {
    gint refs;                /* atomic */
    gint stop;                /* atomic */
    ConnInfo info;
    GAsyncQueue *browse_q;
    GAsyncQueue *xfer_q;
    GMutex pass_lock;
    GHashTable *secrets;      /* passphrases by key path, and the password */
} Conn;

typedef enum {
    M_CONNECTED, M_CONNECT_FAILED, M_LISTED, M_LIST_FAILED, M_ADD_ITEM,
    M_PROGRESS, M_FINISHED, M_DELETED
} MsgKind;

typedef struct {
    MsgKind kind;
    Conn *conn;
    char *path, *text;
    GPtrArray *entries;
    QItem *item;
    guint64 done;
    gboolean upload, ok, conn_failed;
    char *local, *remote;
    guint64 size;
} Msg;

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

typedef struct {
    gboolean remote;
    GtkWidget *view, *path_entry;
    GtkListStore *store;
    char *cwd;
    gboolean block_select;    /* keep a multi-selection for dragging */
    GtkTreePath *pending;
} Panel;

static struct {
    GtkWidget *window, *connect_btn, *conn_list_btn, *proto, *host, *port, *user, *pass;
    GtkWidget *log_view, *queue_view, *pause_btn, *queue_label;
    GtkTextBuffer *log;
    GtkListStore *queue;
    Panel local, remote;
    Conn *conn;
    gboolean connected;
    char *last_target;        /* the server the queue was last working with */
    char *bar_key;            /* SSH key of the saved host in the top bar */
    GQueue pending;
    QItem *active;
    gboolean dirty_local, dirty_remote;
} app;

static void queue_pump(void);
static void panel_load_local(const char *path);
static void remote_list(const char *path);
static void do_disconnect(void);
static gint entry_cmp(gconstpointer a, gconstpointer b);

/* -- small helpers -------------------------------------------------- */

static void log_line(const char *msg)
{
    GtkTextIter end;
    char stamp[16];
    time_t now = time(NULL);
    struct tm tm;
    char *safe, *line;

    localtime_r(&now, &tm);
    strftime(stamp, sizeof stamp, "%H:%M:%S", &tm);
    safe = g_utf8_make_valid(msg, -1);
    line = g_strdup_printf("%s  %s\n", stamp, safe);
    gtk_text_buffer_get_end_iter(app.log, &end);
    gtk_text_buffer_insert(app.log, &end, line, -1);
    g_free(line);
    g_free(safe);

    if (gtk_text_buffer_get_line_count(app.log) > MAX_LOG_LINES) {
        GtkTextIter a, b;
        gtk_text_buffer_get_start_iter(app.log, &a);
        gtk_text_buffer_get_iter_at_line(app.log, &b, 500);
        gtk_text_buffer_delete(app.log, &a, &b);
    }
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(app.log_view),
                                       gtk_text_buffer_get_insert(app.log));
    gtk_text_buffer_get_end_iter(app.log, &end);
    gtk_text_buffer_place_cursor(app.log, &end);
}

static char *path_join(const char *dir, const char *name)
{
    size_t n = strlen(dir);
    if (n && dir[n - 1] == '/')
        return g_strconcat(dir, name, NULL);
    return g_strconcat(dir, "/", name, NULL);
}

static char *path_parent(const char *path)
{
    return g_path_get_dirname(path);
}

static void secret_free(gpointer p)
{
    if (p) {
        memset(p, 0, strlen(p));
        g_free(p);
    }
}

static Conn *conn_ref(Conn *c)
{
    g_atomic_int_inc(&c->refs);
    return c;
}

static void conn_unref(Conn *c)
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

/* -- messages from workers ------------------------------------------ */

static gboolean log_idle(gpointer data)
{
    log_line(data);
    g_free(data);
    return G_SOURCE_REMOVE;
}

static void log_post(const char *msg, void *ud)
{
    (void)ud;
    g_idle_add(log_idle, g_strdup(msg));
}

static void set_connected_ui(const char *label)
{
    gtk_button_set_label(GTK_BUTTON(app.connect_btn), label);
}

static const char *state_text(const QItem *q)
{
    switch (q->state) {
    case ST_PENDING:   return "Pending";
    case ST_ACTIVE:    return q->upload ? "Uploading" : "Downloading";
    case ST_DONE:      return "Done";
    case ST_FAILED:    return "Failed";
    case ST_CANCELLED: return "Cancelled";
    }
    return "";
}

static void queue_update_label(void)
{
    char *text = g_strdup_printf("Queue: %u pending",
                                 g_queue_get_length(&app.pending) +
                                 (app.active ? 1 : 0));
    gtk_label_set_text(GTK_LABEL(app.queue_label), text);
    g_free(text);
}

static void item_show(QItem *q, int pct)
{
    GtkTreePath *p = gtk_tree_row_reference_get_path(q->row);
    GtkTreeIter it;

    if (!p)
        return;
    if (gtk_tree_model_get_iter(GTK_TREE_MODEL(app.queue), &it, p)) {
        gtk_list_store_set(app.queue, &it, Q_STATUS, state_text(q), -1);
        if (pct >= 0)
            gtk_list_store_set(app.queue, &it, Q_PCT, pct, -1);
    }
    gtk_tree_path_free(p);
}

static void item_free(QItem *q)
{
    gtk_tree_row_reference_free(q->row);
    g_free(q->local);
    g_free(q->remote);
    g_free(q);
}

static void item_remove(QItem *q)
{
    GtkTreePath *p = gtk_tree_row_reference_get_path(q->row);
    GtkTreeIter it;

    if (p && gtk_tree_model_get_iter(GTK_TREE_MODEL(app.queue), &it, p))
        gtk_list_store_remove(app.queue, &it);
    if (p)
        gtk_tree_path_free(p);
    item_free(q);
}

static void queue_append(gboolean upload, const char *local, const char *remote,
                         guint64 size)
{
    QItem *q = g_new0(QItem, 1);
    GtkTreeIter it;
    GtkTreePath *p;
    char *sz = g_format_size(size);

    q->upload = upload;
    q->local = g_strdup(local);
    q->remote = g_strdup(remote);
    q->size = size;
    q->state = ST_PENDING;

    gtk_list_store_insert_with_values(app.queue, &it, -1,
        Q_DIR, upload ? "\xe2\x86\x91 Upload" : "\xe2\x86\x93 Download",
        Q_LOCAL, local, Q_REMOTE, remote, Q_SIZE, sz, Q_PCT, 0,
        Q_STATUS, state_text(q), Q_ITEM, q, -1);
    g_free(sz);
    p = gtk_tree_model_get_path(GTK_TREE_MODEL(app.queue), &it);
    q->row = gtk_tree_row_reference_new(GTK_TREE_MODEL(app.queue), p);
    gtk_tree_path_free(p);

    g_queue_push_tail(&app.pending, q);
    queue_update_label();
}

static void queue_pump(void)
{
    QItem *q;

    queue_update_label();
    if (app.active || !app.connected || !app.conn ||
        gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(app.pause_btn)))
        return;
    q = g_queue_pop_head(&app.pending);
    if (!q) {
        if (app.dirty_local) {
            panel_load_local(app.local.cwd);
            app.dirty_local = FALSE;
        }
        if (app.dirty_remote) {
            remote_list(app.remote.cwd);
            app.dirty_remote = FALSE;
        }
        return;
    }
    q->state = ST_ACTIVE;
    g_atomic_int_set(&q->cancel, 0);
    app.active = q;
    item_show(q, 0);
    queue_update_label();
    g_async_queue_push(app.conn->xfer_q, q);
}

static void item_finished(Msg *m)
{
    QItem *q = m->item;

    app.active = NULL;
    if (q->remove_when_done) {
        item_remove(q);
    } else if (q->requeue || m->conn_failed) {
        q->requeue = FALSE;
        q->state = ST_PENDING;
        g_queue_push_head(&app.pending, q);
        item_show(q, 0);
    } else if (m->ok) {
        q->state = ST_DONE;
        if (q->upload)
            app.dirty_remote = TRUE;
        else
            app.dirty_local = TRUE;
        item_show(q, 100);
    } else {
        q->state = g_atomic_int_get(&q->cancel) ? ST_CANCELLED : ST_FAILED;
        item_show(q, -1);
    }
    if (m->conn_failed) {
        /* Do not burn through the whole queue against a dead server. */
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app.pause_btn), TRUE);
        log_line("Transfer connection failed; queue paused.");
    }
    queue_pump();
}

static void on_remote_listed(Msg *m)
{
    GtkTreeIter it;
    guint skipped = 0;

    g_free(app.remote.cwd);
    app.remote.cwd = g_strdup(m->path);
    gtk_entry_set_text(GTK_ENTRY(app.remote.path_entry), m->path);
    gtk_list_store_clear(app.remote.store);
    g_ptr_array_sort(m->entries, entry_cmp);
    if (strcmp(m->path, "/"))
        gtk_list_store_insert_with_values(app.remote.store, &it, -1,
            F_ICON, "go-up", F_NAME, "..", F_IS_DIR, TRUE, -1);
    for (guint i = 0; i < m->entries->len; i++) {
        Entry *e = m->entries->pdata[i];
        char *sz, date[32] = "";
        time_t t = (time_t)e->mtime;
        struct tm tm;

        if (!g_utf8_validate(e->name, -1, NULL)) {
            skipped++;
            continue;
        }
        sz = e->is_dir ? g_strdup("") : g_format_size(e->size);
        if (e->mtime && localtime_r(&t, &tm))
            strftime(date, sizeof date, "%Y-%m-%d %H:%M", &tm);
        gtk_list_store_insert_with_values(app.remote.store, &it, -1,
            F_ICON, e->is_dir ? "folder" : "text-x-generic", F_NAME, e->name,
            F_SIZE, sz, F_DATE, date, F_IS_DIR, e->is_dir,
            F_BYTES, e->size, F_IS_LINK, e->is_link, -1);
        g_free(sz);
    }
    if (skipped) {
        char *t = g_strdup_printf("Skipped %u names that are not valid UTF-8",
                                  skipped);
        log_line(t);
        g_free(t);
    }
}

static gboolean msg_idle(gpointer data)
{
    Msg *m = data;
    gboolean current = m->conn == app.conn;

    switch (m->kind) {
    case M_CONNECTED:
        if (current) {
            app.connected = TRUE;
            set_connected_ui("Disconnect");
            log_line("Connected.");
            remote_list(m->path);
            queue_pump();
        }
        break;
    case M_CONNECT_FAILED:
        if (current) {
            char *t = g_strdup_printf("Connection failed: %s", m->text);
            log_line(t);
            g_free(t);
            do_disconnect();
        }
        break;
    case M_LISTED:
        if (current)
            on_remote_listed(m);
        break;
    case M_LIST_FAILED:
        if (current) {
            char *t = g_strdup_printf("Cannot list %s: %s", m->path, m->text);
            log_line(t);
            g_free(t);
        }
        break;
    case M_ADD_ITEM:
        queue_append(m->upload, m->local, m->remote, m->size);
        queue_pump();
        break;
    case M_PROGRESS:
        if (m->item->size)
            item_show(m->item,
                      (int)MIN(100, m->done * 100 / m->item->size));
        break;
    case M_FINISHED:
        item_finished(m);
        break;
    case M_DELETED:
        log_line(m->text);
        if (!m->conn)
            panel_load_local(app.local.cwd);
        else if (current && app.remote.cwd)
            remote_list(app.remote.cwd);
        if (!m->ok) {           /* the refresh would scroll the log line away */
            GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(app.window),
                GTK_DIALOG_MODAL, GTK_MESSAGE_WARNING, GTK_BUTTONS_OK,
                "Some items could not be deleted");
            gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d),
                "%s\n\nThe log shows which ones and why.", m->text);
            gtk_dialog_run(GTK_DIALOG(d));
            gtk_widget_destroy(d);
        }
        break;
    }
    msg_free(m);
    return G_SOURCE_REMOVE;
}

static void post(Msg *m, Conn *c)
{
    m->conn = conn_ref(c);
    g_idle_add(msg_idle, m);
}

/* -- host key prompt (asked from a worker, answered on the main thread) */

static gboolean hostkey_idle(gpointer data)
{
    HostPrompt *hp = data;
    GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(app.window),
        GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION, GTK_BUTTONS_YES_NO,
        "Trust this server?");
    gboolean ok;

    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d),
        "First connection to %s:%d.\n\nHost key fingerprint:\n%s\n\n"
        "Only continue if this matches the fingerprint your server "
        "administrator gave you.", hp->host, hp->port, hp->fingerprint);
    ok = gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_YES;
    gtk_widget_destroy(d);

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

/* -- key passphrase prompt (same pattern as the host key prompt) ------ */

static gboolean pass_idle(gpointer data)
{
    PassPrompt *pp = data;
    GtkWidget *d = gtk_dialog_new_with_buttons(pp->title,
        GTK_WINDOW(app.window), GTK_DIALOG_MODAL,
        "_Cancel", GTK_RESPONSE_CANCEL, "_OK", GTK_RESPONSE_OK, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(d));
    GtkWidget *entry = gtk_entry_new();
    GtkWidget *label = gtk_label_new(pp->text);
    char *secret = NULL;

    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_box_set_spacing(GTK_BOX(box), 8);
    gtk_entry_set_visibility(GTK_ENTRY(entry), FALSE);
    gtk_entry_set_input_purpose(GTK_ENTRY(entry), GTK_INPUT_PURPOSE_PASSWORD);
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_OK);
    gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), entry, FALSE, FALSE, 0);
    gtk_widget_show_all(d);
    if (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_OK &&
        gtk_entry_get_text(GTK_ENTRY(entry))[0])
        secret = g_strdup(gtk_entry_get_text(GTK_ENTRY(entry)));
    gtk_entry_set_text(GTK_ENTRY(entry), "");
    gtk_widget_destroy(d);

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
        gboolean ok = FALSE, conn_failed = FALSE;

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
            session_logf(s, "%s %s", q->upload ? "Uploading" : "Downloading",
                         q->upload ? q->local : q->remote);
            if (q->upload) {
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
        if (ok)
            log_post(q->upload ? "Upload complete" : "Download complete", NULL);
        else {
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
        post(m, c);
    }
    if (s)
        s->ops->close(s);
    g_free(last_dir);
    conn_unref(c);
    return NULL;
}

/* -- connecting ----------------------------------------------------- */

static void do_disconnect(void)
{
    Conn *c = app.conn;

    if (!c)
        return;
    g_atomic_int_set(&c->stop, 1);
    if (app.active) {
        app.active->requeue = TRUE;
        g_atomic_int_set(&app.active->cancel, 1);
    }
    g_async_queue_push(c->browse_q, job_new(JOB_QUIT, FALSE, NULL, NULL));
    g_async_queue_push(c->xfer_q, c);
    app.conn = NULL;
    app.connected = FALSE;
    conn_unref(c);
    gtk_list_store_clear(app.remote.store);
    gtk_entry_set_text(GTK_ENTRY(app.remote.path_entry), "");
    g_clear_pointer(&app.remote.cwd, g_free);
    set_connected_ui("Connect");
    log_line("Disconnected.");
}

/* Skips an ftp:// or sftp:// prefix, which also decides the protocol. */
static const char *strip_scheme(const char *host, Protocol *proto)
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

static void on_connect(GtkButton *b, gpointer ud)
{
    const char *host = gtk_entry_get_text(GTK_ENTRY(app.host));
    const char *port_s;
    const char *user = gtk_entry_get_text(GTK_ENTRY(app.user));
    Protocol proto = gtk_combo_box_get_active(GTK_COMBO_BOX(app.proto)) == 1
                         ? PROTO_SFTP : PROTO_FTP;
    Conn *c;
    int port;
    char *msg, *target;

    (void)b; (void)ud;
    if (app.conn) {
        do_disconnect();
        return;
    }
    host = strip_scheme(host, &proto);
#ifdef HAVE_SFTP
    /* Keeps the selector, and with it a default port, in step with a prefix. */
    gtk_combo_box_set_active(GTK_COMBO_BOX(app.proto), proto == PROTO_SFTP);
#endif
    port_s = gtk_entry_get_text(GTK_ENTRY(app.port));
    port = port_s[0] ? atoi(port_s) : (proto == PROTO_SFTP ? 22 : 21);
    if (!host[0] || strchr(host, '/') || port < 1 || port > 65535) {
        log_line("Enter a valid hostname and port (1-65535).");
        return;
    }

    /* Queued paths belong to the server they were queued for. Letting them run
     * against another one could write files to the wrong place. */
    target = g_strdup_printf("%d://%s@%s:%d", proto, user, host, port);
    if (app.last_target && strcmp(app.last_target, target) &&
        (app.active || !g_queue_is_empty(&app.pending))) {
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app.pause_btn), TRUE);
        log_line("Different server: queue paused. Press Resume to send its "
                 "items to this server, or remove them.");
    }
    g_free(app.last_target);
    app.last_target = target;

    c = g_new0(Conn, 1);
    c->refs = 3;                /* app, browse thread, xfer thread */
    c->info.proto = proto;
    c->info.host = g_strdup(host);
    c->info.port = port;
    c->info.user = g_strdup(user);
    c->info.key_path = g_strdup(app.bar_key);
    c->browse_q = g_async_queue_new();
    c->xfer_q = g_async_queue_new();
    g_mutex_init(&c->pass_lock);
    c->secrets = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                       secret_free);
    /* A typed password goes where a prompted one would, so a wrong one is
     * corrected once and the transfer session gets the right one. */
    if (gtk_entry_get_text(GTK_ENTRY(app.pass))[0])
        g_hash_table_replace(c->secrets, g_strdup(PASSWORD_SLOT),
                             g_strdup(gtk_entry_get_text(GTK_ENTRY(app.pass))));
    app.conn = c;
    set_connected_ui("Cancel");
    msg = g_strdup_printf("Connecting to %s:%d (%s)...", host, port,
                          proto == PROTO_SFTP ? "SFTP" : "FTP");
    log_line(msg);
    g_free(msg);
    g_thread_unref(g_thread_new("browse", browse_thread, c));
    g_thread_unref(g_thread_new("xfer", xfer_thread, c));
}

/* Enter in a field only ever connects. Unlike the button it must not disconnect,
 * which would stop running transfers. */
static void on_field_activate(GtkEntry *e, gpointer ud)
{
    (void)e; (void)ud;
    if (!app.conn)
        on_connect(NULL, NULL);
}

static gboolean confirm_switch(void)
{
    GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(app.window),
        GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION, GTK_BUTTONS_OK_CANCEL,
        "Disconnect from the current server?");
    gboolean ok;

    if (app.active)
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d),
            "A transfer is running. It will stop and stay in the queue.");
    ok = gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_OK;
    gtk_widget_destroy(d);
    return ok;
}

static void on_connections(GtkButton *b, gpointer ud)
{
    Saved cur, *pick;
    Protocol proto = gtk_combo_box_get_active(GTK_COMBO_BOX(app.proto)) == 1
                         ? PROTO_SFTP : PROTO_FTP;
    const char *host = strip_scheme(gtk_entry_get_text(GTK_ENTRY(app.host)),
                                    &proto);
    const char *port_s;

    (void)b; (void)ud;
#ifdef HAVE_SFTP
    gtk_combo_box_set_active(GTK_COMBO_BOX(app.proto), proto == PROTO_SFTP);
#endif
    port_s = gtk_entry_get_text(GTK_ENTRY(app.port));
    memset(&cur, 0, sizeof cur);
    cur.host = (char *)host;
    cur.user = (char *)gtk_entry_get_text(GTK_ENTRY(app.user));
    cur.key = app.bar_key ? app.bar_key : (char *)"";
    cur.proto = proto;
    cur.port = atoi(port_s);
    if (cur.port < 1 || cur.port > 65535)
        cur.port = proto == PROTO_SFTP ? 22 : 21;

    pick = connections_dialog(GTK_WINDOW(app.window), &cur);
    if (!pick)
        return;
#ifndef HAVE_SFTP
    if (pick->proto == PROTO_SFTP) {
        log_line("This build has no SFTP support.");
        saved_free(pick);
        return;
    }
#endif
    if (app.conn) {
        if (!confirm_switch()) {
            saved_free(pick);
            return;
        }
        do_disconnect();
    }
#ifdef HAVE_SFTP
    gtk_combo_box_set_active(GTK_COMBO_BOX(app.proto), pick->proto == PROTO_SFTP);
#endif
    {
        char port[16];
        g_snprintf(port, sizeof port, "%d", pick->port);
        gtk_entry_set_text(GTK_ENTRY(app.port), port);
    }
    gtk_entry_set_text(GTK_ENTRY(app.host), pick->host);
    gtk_entry_set_text(GTK_ENTRY(app.user), pick->user);
    gtk_entry_set_text(GTK_ENTRY(app.pass), "");
    g_free(app.bar_key);        /* after the entries: editing them clears it */
    app.bar_key = pick->key[0] && pick->proto == PROTO_SFTP
                      ? g_strdup(pick->key) : NULL;
    on_connect(NULL, NULL);
    saved_free(pick);
}

/* A saved key belongs to that host and user, not to whatever is typed next. */
static void on_identity_changed(GtkWidget *w, gpointer ud)
{
    (void)w; (void)ud;
    g_clear_pointer(&app.bar_key, g_free);
}

static void on_proto_changed(GtkComboBox *combo, gpointer ud)
{
    const char *cur = gtk_entry_get_text(GTK_ENTRY(app.port));
    gboolean sftp = gtk_combo_box_get_active(combo) == 1;

    (void)ud;
    if (!cur[0] || !strcmp(cur, "21") || !strcmp(cur, "22"))
        gtk_entry_set_text(GTK_ENTRY(app.port), sftp ? "22" : "21");
}

/* -- file panels ---------------------------------------------------- */

static gint entry_cmp(gconstpointer pa, gconstpointer pb)
{
    const Entry *a = *(Entry *const *)pa, *b = *(Entry *const *)pb;
    if (a->is_dir != b->is_dir)
        return a->is_dir ? -1 : 1;
    return g_utf8_collate(a->name, b->name);
}

static void remote_list(const char *path)
{
    if (app.conn)
        g_async_queue_push(app.conn->browse_q,
                           job_new(JOB_LIST, FALSE, path, NULL));
}

static void panel_load_local(const char *path)
{
    GError *e = NULL;
    GDir *dir = g_dir_open(path, 0, &e);
    GPtrArray *list;
    const char *name;
    GtkTreeIter it;
    char *copy;

    if (!dir) {
        log_line(e->message);
        g_error_free(e);
        return;
    }
    list = g_ptr_array_new_with_free_func(entry_free);
    while ((name = g_dir_read_name(dir))) {
        char *full = path_join(path, name);
        GStatBuf st, target;
        if (g_utf8_validate(name, -1, NULL) && g_lstat(full, &st) == 0) {
            gboolean is_link = S_ISLNK(st.st_mode);
            /* A link shows its target's details; a dangling one still shows,
             * so that it can be deleted. */
            if (is_link && g_stat(full, &target) == 0)
                st = target;
            g_ptr_array_add(list, entry_new(name, (guint64)st.st_size,
                                            st.st_mtime, S_ISDIR(st.st_mode),
                                            is_link));
        }
        g_free(full);
    }
    g_dir_close(dir);
    g_ptr_array_sort(list, entry_cmp);

    copy = g_strdup(path);
    g_free(app.local.cwd);
    app.local.cwd = copy;
    gtk_entry_set_text(GTK_ENTRY(app.local.path_entry), copy);
    gtk_list_store_clear(app.local.store);
    if (strcmp(copy, "/"))
        gtk_list_store_insert_with_values(app.local.store, &it, -1,
            F_ICON, "go-up", F_NAME, "..", F_IS_DIR, TRUE, -1);
    for (guint i = 0; i < list->len; i++) {
        Entry *en = list->pdata[i];
        char *sz = en->is_dir ? g_strdup("") : g_format_size(en->size);
        char date[32] = "";
        time_t t = (time_t)en->mtime;
        struct tm tm;
        if (localtime_r(&t, &tm))
            strftime(date, sizeof date, "%Y-%m-%d %H:%M", &tm);
        gtk_list_store_insert_with_values(app.local.store, &it, -1,
            F_ICON, en->is_dir ? "folder" : "text-x-generic", F_NAME, en->name,
            F_SIZE, sz, F_DATE, date, F_IS_DIR, en->is_dir,
            F_BYTES, en->size, F_IS_LINK, en->is_link, -1);
        g_free(sz);
    }
    g_ptr_array_unref(list);
}

static void panel_navigate(Panel *p, const char *path)
{
    if (p->remote)
        remote_list(path);
    else
        panel_load_local(path);
}

static void panel_refresh(Panel *p)
{
    if (p->cwd)
        panel_navigate(p, p->cwd);
}

static gboolean panel_has_name(Panel *p, const char *name)
{
    GtkTreeModel *m = GTK_TREE_MODEL(p->store);
    GtkTreeIter it;
    gboolean more = gtk_tree_model_get_iter_first(m, &it);

    while (more) {
        char *n;
        gboolean same;
        gtk_tree_model_get(m, &it, F_NAME, &n, -1);
        same = !g_strcmp0(n, name);
        g_free(n);
        if (same)
            return TRUE;
        more = gtk_tree_model_iter_next(m, &it);
    }
    return FALSE;
}

static gboolean confirm_overwrite(guint count, const char *first)
{
    GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(app.window),
        GTK_DIALOG_MODAL, GTK_MESSAGE_WARNING, GTK_BUTTONS_OK_CANCEL,
        "Overwrite existing items?");
    gboolean ok;

    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d),
        count == 1 ? "\"%s\" already exists at the destination."
                   : "\"%s\" and others already exist at the destination.",
        first);
    ok = gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_OK;
    gtk_widget_destroy(d);
    return ok;
}

static void enqueue_path(gboolean upload, const char *src, const char *dst,
                         gboolean is_dir, guint64 size)
{
    if (is_dir)
        g_async_queue_push(app.conn->browse_q,
                           job_new(JOB_EXPAND, upload, src, dst));
    else if (upload)
        queue_append(TRUE, src, dst, size);
    else
        queue_append(FALSE, dst, src, size);
}

/* Queues the selection of src. dst_dir NULL means the other panel's folder. */
static void enqueue_selection(Panel *src, const char *dst_dir)
{
    Panel *dst = src->remote ? &app.local : &app.remote;
    GtkTreeSelection *sel =
        gtk_tree_view_get_selection(GTK_TREE_VIEW(src->view));
    GtkTreeModel *model = GTK_TREE_MODEL(src->store);
    GList *rows, *l;
    GPtrArray *picked;
    gboolean same_dir;
    guint conflicts = 0;
    const char *first = NULL;

    if (!app.connected) {
        log_line("Connect to a server first.");
        return;
    }
    if (!dst->cwd || !src->cwd)
        return;
    if (!dst_dir)
        dst_dir = dst->cwd;
    same_dir = !strcmp(dst_dir, dst->cwd);

    rows = gtk_tree_selection_get_selected_rows(sel, NULL);
    picked = g_ptr_array_new_with_free_func(entry_free);
    for (l = rows; l; l = l->next) {
        GtkTreeIter it;
        char *name;
        gboolean is_dir;
        guint64 size;

        if (!gtk_tree_model_get_iter(model, &it, l->data))
            continue;
        gtk_tree_model_get(model, &it, F_NAME, &name, F_IS_DIR, &is_dir,
                           F_BYTES, &size, -1);
        if (strcmp(name, "..")) {
            g_ptr_array_add(picked, entry_new(name, size, 0, is_dir, FALSE));
            if (same_dir && panel_has_name(dst, name)) {
                if (!conflicts++)
                    first = ((Entry *)picked->pdata[picked->len - 1])->name;
            }
        }
        g_free(name);
    }
    g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);

    if (conflicts == 0 || confirm_overwrite(conflicts, first)) {
        for (guint i = 0; i < picked->len; i++) {
            Entry *e = picked->pdata[i];
            char *s = path_join(src->cwd, e->name);
            char *d = path_join(dst_dir, e->name);
            enqueue_path(!src->remote, s, d, e->is_dir, e->size);
            g_free(s);
            g_free(d);
        }
        queue_pump();
    }
    g_ptr_array_unref(picked);
}

static void on_row_activated(GtkTreeView *v, GtkTreePath *path,
                             GtkTreeViewColumn *col, gpointer ud)
{
    Panel *p = ud;
    GtkTreeIter it;
    char *name;
    gboolean is_dir;

    (void)v; (void)col;
    if (!gtk_tree_model_get_iter(GTK_TREE_MODEL(p->store), &it, path))
        return;
    gtk_tree_model_get(GTK_TREE_MODEL(p->store), &it, F_NAME, &name,
                       F_IS_DIR, &is_dir, -1);
    if (!strcmp(name, "..")) {
        char *up = path_parent(p->cwd);
        panel_navigate(p, up);
        g_free(up);
    } else if (is_dir) {
        char *full = path_join(p->cwd, name);
        panel_navigate(p, full);
        g_free(full);
    } else {
        enqueue_selection(p, NULL);
    }
    g_free(name);
}

static void on_path_activate(GtkEntry *e, gpointer ud)
{
    Panel *p = ud;
    const char *text = gtk_entry_get_text(e);
    if (text[0] == '/' && (!p->remote || app.connected))
        panel_navigate(p, text);
}

static void menu_transfer(GtkMenuItem *i, gpointer ud)
{
    (void)i;
    enqueue_selection(ud, NULL);
}

static void menu_refresh(GtkMenuItem *i, gpointer ud)
{
    (void)i;
    panel_refresh(ud);
}

/* The selected rows, without "..", as Entries named by full path. */
static GPtrArray *panel_selected(Panel *p)
{
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(p->view));
    GtkTreeModel *model = GTK_TREE_MODEL(p->store);
    GList *rows = gtk_tree_selection_get_selected_rows(sel, NULL);
    GPtrArray *out = g_ptr_array_new_with_free_func(entry_free);

    for (GList *l = rows; l && p->cwd; l = l->next) {
        GtkTreeIter it;
        char *name, *full;
        gboolean is_dir, is_link;

        if (!gtk_tree_model_get_iter(model, &it, l->data))
            continue;
        gtk_tree_model_get(model, &it, F_NAME, &name, F_IS_DIR, &is_dir,
                           F_IS_LINK, &is_link, -1);
        if (strcmp(name, "..")) {
            full = path_join(p->cwd, name);
            g_ptr_array_add(out, entry_new(full, 0, 0, is_dir, is_link));
            g_free(full);
        }
        g_free(name);
    }
    g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);
    return out;
}

static gboolean confirm_delete(Panel *p, GPtrArray *items)
{
    GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(app.window),
        GTK_DIALOG_MODAL, GTK_MESSAGE_WARNING, GTK_BUTTONS_NONE,
        "Delete %u item(s) from %s?", items->len,
        p->remote ? "the server" : "this computer");
    GString *names = g_string_new(NULL);
    gboolean has_dir = FALSE, ok;

    for (guint i = 0; i < items->len; i++) {
        Entry *e = items->pdata[i];
        char *base = g_path_get_basename(e->name);
        if (e->is_dir && !e->is_link)
            has_dir = TRUE;
        if (i < 8)
            g_string_append_printf(names, "%s\n", base);
        else if (i == 8)
            g_string_append_printf(names, "...and %u more\n", items->len - 8);
        g_free(base);
    }
    g_string_append(names, has_dir
        ? "\nFolders are deleted with everything inside them. "
          "This cannot be undone."
        : "\nThis cannot be undone.");
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "%s",
                                             names->str);
    g_string_free(names, TRUE);
    gtk_dialog_add_button(GTK_DIALOG(d), "_Cancel", GTK_RESPONSE_CANCEL);
    gtk_dialog_add_button(GTK_DIALOG(d), "_Delete", GTK_RESPONSE_OK);
    gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_CANCEL);
    ok = gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_OK;
    gtk_widget_destroy(d);
    return ok;
}

static void menu_delete(GtkMenuItem *i, gpointer ud)
{
    Panel *p = ud;
    GPtrArray *items = panel_selected(p);

    (void)i;
    if (items->len == 0 || (p->remote && !app.conn) ||
        !confirm_delete(p, items)) {
        g_ptr_array_unref(items);
        return;
    }
    if (!p->remote) {
        g_thread_unref(g_thread_new("delete", delete_local_thread, items));
    } else if (app.conn) {      /* the dialog ran a main loop */
        Job *j = job_new(JOB_DELETE, FALSE, NULL, NULL);
        j->items = items;
        g_async_queue_push(app.conn->browse_q, j);
    } else {
        g_ptr_array_unref(items);
    }
}

/* Keeps a multi-selection intact while the press might start a drag. */
static gboolean select_allowed(GtkTreeSelection *sel, GtkTreeModel *m,
                               GtkTreePath *path, gboolean selected, gpointer ud)
{
    Panel *p = ud;
    (void)sel; (void)m; (void)path; (void)selected;
    return !p->block_select;
}

static gboolean on_panel_press(GtkWidget *w, GdkEventButton *ev, gpointer ud)
{
    Panel *p = ud;
    GtkTreeView *view = GTK_TREE_VIEW(w);
    GtkTreeSelection *sel = gtk_tree_view_get_selection(view);
    GtkTreePath *path = NULL;

    if (ev->type != GDK_BUTTON_PRESS)
        return FALSE;
    gtk_tree_view_get_path_at_pos(view, (gint)ev->x, (gint)ev->y, &path, NULL,
                                  NULL, NULL);
    if (ev->button == 3) {
        GtkWidget *menu = gtk_menu_new();
        GtkWidget *a = gtk_menu_item_new_with_label(
            p->remote ? "Download" : "Upload");
        GtkWidget *b = gtk_menu_item_new_with_label("Refresh");
        GtkWidget *del = gtk_menu_item_new_with_label("Delete...");
        GPtrArray *picked;

        /* A click on empty space must not act on an old selection. */
        if (!path || !gtk_tree_selection_path_is_selected(sel, path))
            gtk_tree_selection_unselect_all(sel);
        if (path)
            gtk_tree_selection_select_path(sel, path);
        picked = panel_selected(p);
        gtk_widget_set_sensitive(a, picked->len > 0);
        gtk_widget_set_sensitive(del, picked->len > 0 &&
                                      (!p->remote || app.connected));
        g_ptr_array_unref(picked);
        g_signal_connect(a, "activate", G_CALLBACK(menu_transfer), p);
        g_signal_connect(b, "activate", G_CALLBACK(menu_refresh), p);
        g_signal_connect(del, "activate", G_CALLBACK(menu_delete), p);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), a);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), b);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu),
                              gtk_separator_menu_item_new());
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), del);
        gtk_widget_show_all(menu);
        gtk_menu_popup_at_pointer(GTK_MENU(menu), (GdkEvent *)ev);
        if (path)
            gtk_tree_path_free(path);
        return TRUE;
    }
    if (ev->button == 1 && path &&
        !(ev->state & (GDK_SHIFT_MASK | GDK_CONTROL_MASK)) &&
        gtk_tree_selection_path_is_selected(sel, path) &&
        gtk_tree_selection_count_selected_rows(sel) > 1) {
        p->block_select = TRUE;
        p->pending = path;
        return FALSE;
    }
    if (path)
        gtk_tree_path_free(path);
    return FALSE;
}

static gboolean on_panel_release(GtkWidget *w, GdkEventButton *ev, gpointer ud)
{
    Panel *p = ud;
    (void)ev;
    p->block_select = FALSE;
    if (p->pending) {           /* a plain click on one of the selected rows */
        GtkTreeSelection *sel =
            gtk_tree_view_get_selection(GTK_TREE_VIEW(w));
        gtk_tree_selection_unselect_all(sel);
        gtk_tree_selection_select_path(sel, p->pending);
        g_clear_pointer(&p->pending, gtk_tree_path_free);
    }
    return FALSE;
}

/* -- drag and drop -------------------------------------------------- */

static void on_drag_begin(GtkWidget *w, GdkDragContext *ctx, gpointer ud)
{
    Panel *p = ud;
    guint n = gtk_tree_selection_count_selected_rows(
        gtk_tree_view_get_selection(GTK_TREE_VIEW(w)));

    g_clear_pointer(&p->pending, gtk_tree_path_free);
    gtk_drag_set_icon_name(ctx, n > 1 ? "folder-documents" : "text-x-generic",
                           0, 0);
}

static void on_drag_end(GtkWidget *w, GdkDragContext *ctx, gpointer ud)
{
    Panel *p = ud;
    (void)w; (void)ctx;
    p->block_select = FALSE;
}

static void on_drag_get(GtkWidget *w, GdkDragContext *ctx, GtkSelectionData *d,
                        guint info, guint time_, gpointer ud)
{
    /* The drop side reads the source panel's selection; this is a token. */
    (void)w; (void)ctx; (void)info; (void)time_; (void)ud;
    gtk_selection_data_set(d, gtk_selection_data_get_target(d), 8,
                           (const guchar *)"ketch", 5);
}

/* The folder row under the pointer in panel p, or NULL. */
static char *panel_folder_at(Panel *p, int wx, int wy, GtkTreePath **out)
{
    GtkTreeView *v = GTK_TREE_VIEW(p->view);
    GtkTreeModel *m = GTK_TREE_MODEL(p->store);
    GtkTreePath *path = NULL;
    GtkTreeIter it;
    char *name = NULL, *full = NULL;
    gboolean is_dir = FALSE;
    int bx, by;

    gtk_tree_view_convert_widget_to_bin_window_coords(v, wx, wy, &bx, &by);
    if (!gtk_tree_view_get_path_at_pos(v, bx, by, &path, NULL, NULL, NULL))
        return NULL;
    if (gtk_tree_model_get_iter(m, &it, path)) {
        gtk_tree_model_get(m, &it, F_NAME, &name, F_IS_DIR, &is_dir, -1);
        if (is_dir && p->cwd)
            full = strcmp(name, "..") ? path_join(p->cwd, name)
                                      : path_parent(p->cwd);
    }
    g_free(name);
    if (full && out)
        *out = path;
    else
        gtk_tree_path_free(path);
    return full;
}

static gboolean on_drag_motion(GtkWidget *w, GdkDragContext *ctx, int x, int y,
                               guint time_, gpointer ud)
{
    Panel *p = ud;
    GtkTreePath *path = NULL;
    char *dir = panel_folder_at(p, x, y, &path);

    (void)w; (void)ctx; (void)time_;
    gtk_tree_view_set_drag_dest_row(GTK_TREE_VIEW(p->view), path,
                                    GTK_TREE_VIEW_DROP_INTO_OR_AFTER);
    g_free(dir);
    if (path)
        gtk_tree_path_free(path);
    return FALSE;               /* default handling sets the drag status */
}

static void on_drag_leave(GtkWidget *w, GdkDragContext *ctx, guint time_,
                          gpointer ud)
{
    Panel *p = ud;
    (void)w; (void)ctx; (void)time_;
    gtk_tree_view_set_drag_dest_row(GTK_TREE_VIEW(p->view), NULL,
                                    GTK_TREE_VIEW_DROP_INTO_OR_AFTER);
}

static Panel *source_panel(GdkDragContext *ctx)
{
    GtkWidget *w = gtk_drag_get_source_widget(ctx);
    if (w == app.local.view)
        return &app.local;
    if (w == app.remote.view)
        return &app.remote;
    return NULL;
}

/* A drop may need the overwrite dialog, and a nested main loop must not run
 * inside the drag-data-received handler, so the work happens from idle. */
typedef struct {
    Panel *src;
    char *dir;
} DropReq;

static gboolean drop_idle(gpointer data)
{
    DropReq *r = data;
    enqueue_selection(r->src, r->dir);
    g_free(r->dir);
    g_free(r);
    return G_SOURCE_REMOVE;
}

static void defer_drop(Panel *src, const char *dir)
{
    DropReq *r = g_new0(DropReq, 1);
    r->src = src;
    r->dir = g_strdup(dir);
    g_idle_add(drop_idle, r);
}

/* Files dropped from a file manager are always uploads. */
static void enqueue_uris(GtkSelectionData *d, const char *dst_dir)
{
    char **uris = gtk_selection_data_get_uris(d);

    if (!uris)
        return;
    if (!app.connected || !dst_dir) {
        log_line("Connect to a server first.");
        g_strfreev(uris);
        return;
    }
    for (char **u = uris; *u; u++) {
        char *path = g_filename_from_uri(*u, NULL, NULL);
        GStatBuf st;

        if (path && g_stat(path, &st) == 0) {
            char *base = g_path_get_basename(path);
            char *dst = path_join(dst_dir, base);
            enqueue_path(TRUE, path, dst, S_ISDIR(st.st_mode),
                         (guint64)st.st_size);
            g_free(dst);
            g_free(base);
        }
        g_free(path);
    }
    g_strfreev(uris);
    queue_pump();
}

static void on_panel_drop(GtkWidget *w, GdkDragContext *ctx, int x, int y,
                          GtkSelectionData *d, guint info, guint time_,
                          gpointer ud)
{
    Panel *p = ud;
    char *dir = panel_folder_at(p, x, y, NULL);

    (void)w; (void)time_;
    if (info == TARGET_URIS) {
        if (p->remote)
            enqueue_uris(d, dir ? dir : p->cwd);
        else
            log_line("Drop files on the remote panel to upload them.");
    } else {
        Panel *src = source_panel(ctx);
        if (src && src != p)    /* a drop onto its own panel is a no-op */
            defer_drop(src, dir);
    }
    g_free(dir);
}

static void on_queue_drop(GtkWidget *w, GdkDragContext *ctx, int x, int y,
                          GtkSelectionData *d, guint info, guint time_,
                          gpointer ud)
{
    (void)w; (void)x; (void)y; (void)time_; (void)ud;
    if (info == TARGET_URIS) {
        enqueue_uris(d, app.remote.cwd);
    } else {
        Panel *src = source_panel(ctx);
        if (src)
            defer_drop(src, NULL);
    }
}

/* -- queue actions -------------------------------------------------- */

static void on_pause_toggled(GtkToggleButton *b, gpointer ud)
{
    (void)ud;
    gtk_button_set_label(GTK_BUTTON(b),
                         gtk_toggle_button_get_active(b) ? "Resume" : "Pause");
    queue_pump();
}

static void queue_remove_selected(void)
{
    GtkTreeSelection *sel =
        gtk_tree_view_get_selection(GTK_TREE_VIEW(app.queue_view));
    GtkTreeModel *m = GTK_TREE_MODEL(app.queue);
    GList *rows = gtk_tree_selection_get_selected_rows(sel, NULL), *l;
    GList *items = NULL;

    /* Row paths shift while removing, so resolve them to items first. */
    for (l = rows; l; l = l->next) {
        GtkTreeIter it;
        QItem *q;
        if (gtk_tree_model_get_iter(m, &it, l->data)) {
            gtk_tree_model_get(m, &it, Q_ITEM, &q, -1);
            items = g_list_prepend(items, q);
        }
    }
    g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);

    for (l = items; l; l = l->next) {
        QItem *q = l->data;
        if (q == app.active) {
            /* The worker still uses it; it goes away in item_finished(). */
            q->remove_when_done = TRUE;
            g_atomic_int_set(&q->cancel, 1);
        } else {
            g_queue_remove(&app.pending, q);
            item_remove(q);
        }
    }
    g_list_free(items);
    queue_update_label();
}

static void on_queue_remove(GtkButton *b, gpointer ud)
{
    (void)b; (void)ud;
    queue_remove_selected();
}

static gboolean on_queue_key(GtkWidget *w, GdkEventKey *ev, gpointer ud)
{
    (void)w; (void)ud;
    if (ev->keyval != GDK_KEY_Delete)
        return FALSE;
    queue_remove_selected();
    return TRUE;
}

static void on_queue_clear(GtkButton *b, gpointer ud)
{
    GtkTreeModel *m = GTK_TREE_MODEL(app.queue);
    GtkTreeIter it;
    gboolean more = gtk_tree_model_get_iter_first(m, &it);

    (void)b; (void)ud;
    while (more) {
        QItem *q;
        gtk_tree_model_get(m, &it, Q_ITEM, &q, -1);
        if (q->state == ST_DONE) {
            more = gtk_list_store_remove(app.queue, &it);
            item_free(q);
        } else {
            more = gtk_tree_model_iter_next(m, &it);
        }
    }
}

static void on_queue_retry(GtkButton *b, gpointer ud)
{
    GtkTreeModel *m = GTK_TREE_MODEL(app.queue);
    GtkTreeIter it;
    gboolean more = gtk_tree_model_get_iter_first(m, &it);

    (void)b; (void)ud;
    while (more) {
        QItem *q;
        gtk_tree_model_get(m, &it, Q_ITEM, &q, -1);
        if (q->state == ST_FAILED || q->state == ST_CANCELLED) {
            q->state = ST_PENDING;
            g_queue_push_tail(&app.pending, q);
            item_show(q, 0);
        }
        more = gtk_tree_model_iter_next(m, &it);
    }
    queue_pump();
}

/* -- window construction -------------------------------------------- */

static const GtkTargetEntry drag_targets[] = {
    { (gchar *)DND_TARGET, GTK_TARGET_SAME_APP, TARGET_FILES },
};
static const GtkTargetEntry drop_targets[] = {
    { (gchar *)DND_TARGET, GTK_TARGET_SAME_APP, TARGET_FILES },
    { (gchar *)"text/uri-list", 0, TARGET_URIS },
};

static GtkWidget *scrolled(GtkWidget *child)
{
    GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(sw), GTK_SHADOW_IN);
    gtk_container_add(GTK_CONTAINER(sw), child);
    return sw;
}

static GtkTreeViewColumn *text_column(GtkWidget *view, const char *title,
                                      int col, gboolean expand)
{
    GtkCellRenderer *r = gtk_cell_renderer_text_new();
    GtkTreeViewColumn *c =
        gtk_tree_view_column_new_with_attributes(title, r, "text", col, NULL);

    if (expand)
        g_object_set(r, "ellipsize", PANGO_ELLIPSIZE_MIDDLE, NULL);
    gtk_tree_view_column_set_resizable(c, TRUE);
    gtk_tree_view_column_set_expand(c, expand);
    gtk_tree_view_append_column(GTK_TREE_VIEW(view), c);
    return c;
}

static GtkWidget *build_panel(Panel *p, gboolean remote, const char *title)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkTreeViewColumn *col;
    GtkCellRenderer *r;
    GtkTreeSelection *sel;

    p->remote = remote;
    p->store = gtk_list_store_new(F_N, G_TYPE_STRING, G_TYPE_STRING,
                                  G_TYPE_STRING, G_TYPE_STRING, G_TYPE_BOOLEAN,
                                  G_TYPE_UINT64, G_TYPE_BOOLEAN);
    p->view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(p->store));
    p->path_entry = gtk_entry_new();
    gtk_widget_set_hexpand(p->path_entry, TRUE);
    gtk_box_pack_start(GTK_BOX(row), gtk_label_new(title), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), p->path_entry, TRUE, TRUE, 0);
    g_signal_connect(p->path_entry, "activate", G_CALLBACK(on_path_activate), p);

    col = gtk_tree_view_column_new();
    gtk_tree_view_column_set_title(col, "Name");
    r = gtk_cell_renderer_pixbuf_new();
    gtk_tree_view_column_pack_start(col, r, FALSE);
    gtk_tree_view_column_add_attribute(col, r, "icon-name", F_ICON);
    r = gtk_cell_renderer_text_new();
    g_object_set(r, "ellipsize", PANGO_ELLIPSIZE_MIDDLE, NULL);
    gtk_tree_view_column_pack_start(col, r, TRUE);
    gtk_tree_view_column_add_attribute(col, r, "text", F_NAME);
    gtk_tree_view_column_set_expand(col, TRUE);
    gtk_tree_view_column_set_resizable(col, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(p->view), col);
    text_column(p->view, "Size", F_SIZE, FALSE);
    text_column(p->view, "Modified", F_DATE, FALSE);

    sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(p->view));
    gtk_tree_selection_set_mode(sel, GTK_SELECTION_MULTIPLE);
    gtk_tree_selection_set_select_function(sel, select_allowed, p, NULL);

    g_signal_connect(p->view, "row-activated", G_CALLBACK(on_row_activated), p);
    g_signal_connect(p->view, "button-press-event",
                     G_CALLBACK(on_panel_press), p);
    g_signal_connect(p->view, "button-release-event",
                     G_CALLBACK(on_panel_release), p);

    gtk_drag_source_set(p->view, GDK_BUTTON1_MASK, drag_targets,
                        G_N_ELEMENTS(drag_targets), GDK_ACTION_COPY);
    gtk_drag_dest_set(p->view, GTK_DEST_DEFAULT_ALL, drop_targets,
                      G_N_ELEMENTS(drop_targets), GDK_ACTION_COPY);
    g_signal_connect(p->view, "drag-begin", G_CALLBACK(on_drag_begin), p);
    g_signal_connect(p->view, "drag-end", G_CALLBACK(on_drag_end), p);
    g_signal_connect(p->view, "drag-data-get", G_CALLBACK(on_drag_get), p);
    g_signal_connect(p->view, "drag-motion", G_CALLBACK(on_drag_motion), p);
    g_signal_connect(p->view, "drag-leave", G_CALLBACK(on_drag_leave), p);
    g_signal_connect(p->view, "drag-data-received",
                     G_CALLBACK(on_panel_drop), p);

    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), scrolled(p->view), TRUE, TRUE, 0);
    return box;
}

static GtkWidget *build_queue(void)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *retry = gtk_button_new_with_label("Retry failed");
    GtkWidget *remove = gtk_button_new_with_label("Remove / cancel selected");
    GtkWidget *clear = gtk_button_new_with_label("Clear finished");
    GtkCellRenderer *r = gtk_cell_renderer_progress_new();
    GtkTreeViewColumn *col;

    app.queue = gtk_list_store_new(Q_N, G_TYPE_STRING, G_TYPE_STRING,
                                   G_TYPE_STRING, G_TYPE_STRING, G_TYPE_INT,
                                   G_TYPE_STRING, G_TYPE_POINTER);
    app.queue_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(app.queue));
    text_column(app.queue_view, "Direction", Q_DIR, FALSE);
    text_column(app.queue_view, "Local file", Q_LOCAL, TRUE);
    text_column(app.queue_view, "Remote file", Q_REMOTE, TRUE);
    text_column(app.queue_view, "Size", Q_SIZE, FALSE);
    col = gtk_tree_view_column_new_with_attributes("Status", r, "value", Q_PCT,
                                                   "text", Q_STATUS, NULL);
    gtk_tree_view_column_set_min_width(col, 130);
    gtk_tree_view_append_column(GTK_TREE_VIEW(app.queue_view), col);
    gtk_tree_selection_set_mode(
        gtk_tree_view_get_selection(GTK_TREE_VIEW(app.queue_view)),
        GTK_SELECTION_MULTIPLE);

    gtk_drag_dest_set(app.queue_view, GTK_DEST_DEFAULT_ALL, drop_targets,
                      G_N_ELEMENTS(drop_targets), GDK_ACTION_COPY);
    g_signal_connect(app.queue_view, "drag-data-received",
                     G_CALLBACK(on_queue_drop), NULL);
    g_signal_connect(app.queue_view, "key-press-event",
                     G_CALLBACK(on_queue_key), NULL);

    app.queue_label = gtk_label_new("Queue: 0 pending");
    app.pause_btn = gtk_toggle_button_new_with_label("Pause");
    g_signal_connect(app.pause_btn, "toggled",
                     G_CALLBACK(on_pause_toggled), NULL);
    g_signal_connect(retry, "clicked", G_CALLBACK(on_queue_retry), NULL);
    g_signal_connect(remove, "clicked", G_CALLBACK(on_queue_remove), NULL);
    g_signal_connect(clear, "clicked", G_CALLBACK(on_queue_clear), NULL);

    gtk_box_pack_start(GTK_BOX(row), app.queue_label, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(row), clear, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(row), remove, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(row), retry, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(row), app.pause_btn, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), scrolled(app.queue_view), TRUE, TRUE, 0);
    return box;
}

static GtkWidget *labelled(GtkWidget *bar, const char *text, GtkWidget *entry,
                           int width)
{
    gtk_box_pack_start(GTK_BOX(bar), gtk_label_new(text), FALSE, FALSE, 0);
    gtk_entry_set_width_chars(GTK_ENTRY(entry), width);
    gtk_box_pack_start(GTK_BOX(bar), entry, width >= 18, width >= 18, 0);
    return entry;
}

static GtkWidget *build_bar(void)
{
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

    app.conn_list_btn = gtk_button_new_with_label("Connections...");
    g_signal_connect(app.conn_list_btn, "clicked",
                     G_CALLBACK(on_connections), NULL);
    gtk_box_pack_start(GTK_BOX(bar), app.conn_list_btn, FALSE, FALSE, 0);

    app.proto = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.proto), "FTP");
#ifdef HAVE_SFTP
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.proto), "SFTP");
#endif
    gtk_box_pack_start(GTK_BOX(bar), app.proto, FALSE, FALSE, 0);

    app.host = labelled(bar, "Host", gtk_entry_new(), 18);
    app.port = labelled(bar, "Port", gtk_entry_new(), 5);
    app.user = labelled(bar, "User", gtk_entry_new(), 10);
    app.pass = labelled(bar, "Password", gtk_entry_new(), 10);
    gtk_entry_set_visibility(GTK_ENTRY(app.pass), FALSE);
    gtk_entry_set_input_purpose(GTK_ENTRY(app.pass),
                                GTK_INPUT_PURPOSE_PASSWORD);

    app.connect_btn = gtk_button_new_with_label("Connect");
    gtk_box_pack_end(GTK_BOX(bar), app.connect_btn, FALSE, FALSE, 0);

    g_signal_connect(app.proto, "changed", G_CALLBACK(on_proto_changed), NULL);
#ifdef HAVE_SFTP
    gtk_combo_box_set_active(GTK_COMBO_BOX(app.proto), 1);
#else
    gtk_combo_box_set_active(GTK_COMBO_BOX(app.proto), 0);
#endif
    g_signal_connect(app.connect_btn, "clicked", G_CALLBACK(on_connect), NULL);
    g_signal_connect(app.host, "changed", G_CALLBACK(on_identity_changed), NULL);
    g_signal_connect(app.user, "changed", G_CALLBACK(on_identity_changed), NULL);
    g_signal_connect(app.host, "activate", G_CALLBACK(on_field_activate), NULL);
    g_signal_connect(app.port, "activate", G_CALLBACK(on_field_activate), NULL);
    g_signal_connect(app.user, "activate", G_CALLBACK(on_field_activate), NULL);
    g_signal_connect(app.pass, "activate", G_CALLBACK(on_field_activate), NULL);
    return bar;
}

static GtkWidget *build_window(void)
{
    GtkWidget *win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    GtkWidget *outer = gtk_paned_new(GTK_ORIENTATION_VERTICAL);
    GtkWidget *inner = gtk_paned_new(GTK_ORIENTATION_VERTICAL);
    GtkWidget *files = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);

    gtk_window_set_title(GTK_WINDOW(win), "Ketch");
    gtk_window_set_default_size(GTK_WINDOW(win), 1100, 760);
    gtk_container_set_border_width(GTK_CONTAINER(root), 6);
    g_signal_connect(win, "destroy", G_CALLBACK(gtk_main_quit), NULL);

    app.log_view = gtk_text_view_new();
    app.log = gtk_text_view_get_buffer(GTK_TEXT_VIEW(app.log_view));
    gtk_text_view_set_editable(GTK_TEXT_VIEW(app.log_view), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(app.log_view), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(app.log_view), TRUE);

    gtk_paned_pack1(GTK_PANED(files),
                    build_panel(&app.local, FALSE, "Local"), TRUE, FALSE);
    gtk_paned_pack2(GTK_PANED(files),
                    build_panel(&app.remote, TRUE, "Remote"), TRUE, FALSE);
    gtk_paned_set_position(GTK_PANED(files), 545);

    gtk_paned_pack1(GTK_PANED(inner), files, TRUE, FALSE);
    gtk_paned_pack2(GTK_PANED(inner), build_queue(), FALSE, FALSE);
    gtk_paned_set_position(GTK_PANED(inner), 390);

    gtk_paned_pack1(GTK_PANED(outer), scrolled(app.log_view), FALSE, FALSE);
    gtk_paned_pack2(GTK_PANED(outer), inner, TRUE, FALSE);
    gtk_paned_set_position(GTK_PANED(outer), 120);

    gtk_box_pack_start(GTK_BOX(root), build_bar(), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(root), outer, TRUE, TRUE, 0);
    gtk_container_add(GTK_CONTAINER(win), root);
    return win;
}

/* The icon is compiled in, so it shows even when Ketch isn't installed. */
static void set_icon(void)
{
    GList *icons = NULL;

    for (gsize i = 0; i < G_N_ELEMENTS(icon_pngs); i++) {
        GdkPixbufLoader *l = gdk_pixbuf_loader_new();

        if (gdk_pixbuf_loader_write(l, icon_pngs[i].data, icon_pngs[i].size,
                                    NULL) &&
            gdk_pixbuf_loader_close(l, NULL))
            icons = g_list_append(icons,
                                  g_object_ref(gdk_pixbuf_loader_get_pixbuf(l)));
        g_object_unref(l);
    }
    gtk_window_set_default_icon_list(icons);
    g_list_free_full(icons, g_object_unref);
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

int main(int argc, char **argv)
{
    /* Before gtk_init: desktops match this to ketch.desktop for the taskbar. */
    g_set_prgname("ketch");
    g_set_application_name("Ketch");
    gtk_init(&argc, &argv);
    set_icon();
    migrate_config();
#ifdef HAVE_SFTP
    if (libssh2_init(0) != 0) {
        g_printerr("libssh2_init failed\n");
        return 1;
    }
#endif
    g_queue_init(&app.pending);
    app.window = build_window();
    panel_load_local(g_get_home_dir());
    gtk_widget_show_all(app.window);
    log_line("Ready.");
    gtk_main();
#ifdef HAVE_SFTP
    libssh2_exit();
#endif
    return 0;
}
