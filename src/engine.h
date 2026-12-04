/* engine.h - the connection engine shared by ketch (GTK) and ketch-tui.
 *
 * All functions here are called from the main thread, and every EngineUI
 * callback runs on it. The main thread must run a GLib main loop: results
 * arrive through it.
 */
#ifndef KETCH_ENGINE_H
#define KETCH_ENGINE_H

#include "proto.h"

#define MAX_DEPTH 64

typedef enum {
    ST_PENDING, ST_ACTIVE, ST_DONE, ST_FAILED, ST_CANCELLED, ST_SKIPPED
} State;

/* Answers to "this file already exists" */
typedef enum {
    OW_OVERWRITE, OW_SKIP,            /* this file only */
    OW_OVERWRITE_ALL, OW_SKIP_ALL,    /* the rest of the queue too */
    OW_NEWER_ALL                      /* the rest of the queue: only files
                                         older than the one being copied */
} Overwrite;

typedef struct {
    gboolean upload;
    char *local, *remote;
    guint64 size;
    State state;
    gint cancel;              /* atomic */
    gboolean requeue;         /* back to pending when the worker finishes */
    gboolean remove_when_done;
    int pct;                  /* last progress shown, for the interface */
    gpointer ui;              /* the interface's own data for this item */
} QItem;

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
    gboolean upload, ok, conn_failed, skipped;
    char *local, *remote;
    guint64 size;
} Msg;

typedef struct {
    /* A result from a worker. The engine frees m afterwards. M_DELETED has
     * m->conn NULL for a local delete. */
    void (*message)(Msg *m);
    void (*log)(const char *line);
    /* May run a modal dialog; the asking worker waits for the answer. */
    gboolean (*confirm_hostkey)(const char *host, int port,
                                const char *fingerprint);
    /* Returns a g_malloc'd secret, or NULL when the user cancels. */
    char *(*ask_secret)(const char *title, const char *text);
    /* The destination of q exists. old_* describe it, new_* the file being
     * copied; an mtime of 0 is unknown. Called only when no earlier "all"
     * answer decides. A closed dialog should mean OW_SKIP. */
    Overwrite (*ask_overwrite)(const QItem *q, guint64 old_size,
                               gint64 old_mtime, guint64 new_size,
                               gint64 new_mtime);
} EngineUI;

gboolean engine_init(const EngineUI *ui);
void engine_exit(void);

/* Starts a connection; M_CONNECTED or M_CONNECT_FAILED follows. The caller
 * owns one reference, which engine_disconnect() gives up. An empty password
 * or key_path means none. */
Conn *engine_connect(Protocol proto, const char *host, int port,
                     const char *user, const char *key_path,
                     const char *password);
void engine_disconnect(Conn *c);

void engine_list(Conn *c, const char *path);              /* M_LISTED */
/* Queues a folder's contents with M_ADD_ITEM messages. */
void engine_expand(Conn *c, gboolean upload, const char *src, const char *dst);
/* Both take ownership of items: Entries whose names are full paths. */
void engine_delete_remote(Conn *c, GPtrArray *items);     /* M_DELETED */
void engine_delete_local(GPtrArray *items);               /* M_DELETED */
/* Starts one transfer; M_PROGRESS and then M_FINISHED follow. One at a time. */
void engine_transfer(Conn *c, QItem *q);

/* Forgets an "all" answer to the overwrite question. Call it when the queue
 * has emptied, so that the next batch of copies asks again. */
void engine_reset_overwrite(void);

/* Helpers */
void log_post(const char *msg, void *ud);    /* any thread */
char *path_join(const char *dir, const char *name);
char *path_parent(const char *path);
void secret_free(gpointer p);
Conn *conn_ref(Conn *c);
void conn_unref(Conn *c);
gint entry_cmp(gconstpointer a, gconstpointer b);   /* folders first, by name */
/* Skips an ftp:// or sftp:// prefix, which also decides the protocol. */
const char *engine_strip_scheme(const char *host, Protocol *proto);

#endif
