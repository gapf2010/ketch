/* proto.h - protocol-independent session interface.
 *
 * A Session is used by exactly one thread at a time. All paths are absolute.
 * Every function reporting failure stores a newly allocated message in *err.
 */
#ifndef KETCH_PROTO_H
#define KETCH_PROTO_H

#include <glib.h>

#define NET_TIMEOUT_SECS 30

typedef enum { PROTO_FTP, PROTO_SFTP } Protocol;

typedef struct {
    Protocol proto;
    char *host;
    int port;
    char *user;
    char *pass;       /* tried first when not empty */
    char *key_path;   /* SFTP: use this key instead of looking for one */
} ConnInfo;

typedef struct {
    char *name;
    guint64 size;
    gint64 mtime;     /* Unix time, 0 when unknown */
    gboolean is_dir;
    gboolean is_link;
} Entry;

typedef void (*LogFn)(const char *msg, void *ud);
/* Return FALSE to abort the transfer. */
typedef gboolean (*ProgressFn)(guint64 done, void *ud);
/* Ask the user whether to trust a new SSH host key. May block. */
typedef gboolean (*HostKeyFn)(const char *host, int port,
                              const char *fingerprint, void *ud);

/* Ask for the passphrase of a private key. retry is TRUE after a wrong one.
 * Returns a g_malloc'd string, or NULL to skip this key. May block. */
typedef char *(*PassphraseFn)(const char *key_path, gboolean retry, void *ud);

/* Ask for the login password when the server requires one. Same rules as
 * PassphraseFn: retry is TRUE after a wrong one, NULL gives up. May block. */
typedef char *(*PasswordFn)(const char *host, const char *user, gboolean retry,
                            void *ud);

typedef struct {
    HostKeyFn hostkey;
    PassphraseFn passphrase;  /* may be NULL */
    PasswordFn password;      /* may be NULL */
    void *ud;
} SessionCallbacks;

typedef struct Session Session;

typedef struct {
    GPtrArray *(*list)(Session *s, const char *path, char **err);
    gboolean (*download)(Session *s, const char *remote, const char *local,
                         ProgressFn cb, void *ud, char **err);
    gboolean (*upload)(Session *s, const char *local, const char *remote,
                       ProgressFn cb, void *ud, char **err);
    void (*make_dir)(Session *s, const char *path);  /* errors are ignored */
    /* remove_file also removes a symlink itself, never what it points to. */
    gboolean (*remove_file)(Session *s, const char *path, char **err);
    gboolean (*remove_dir)(Session *s, const char *path, char **err); /* empty */
    /* Whether a regular file exists at path: 1 yes (size and mtime filled in,
     * mtime 0 when unknown), 0 no, -1 can't tell. Links are followed. */
    int (*stat)(Session *s, const char *path, guint64 *size, gint64 *mtime);
    gboolean (*ping)(Session *s);
    void (*close)(Session *s);
} SessionOps;

struct Session {
    const SessionOps *ops;
    LogFn log;
    void *log_ud;
    char *home;       /* initial remote directory */
    gboolean dead;    /* connection-level failure: reopen before reuse */
};

Session *session_open(const ConnInfo *info, LogFn log,
                      const SessionCallbacks *cb, char **err);

Session *ftp_open(const ConnInfo *info, LogFn log, const SessionCallbacks *cb,
                  char **err);
#ifdef HAVE_SFTP
Session *sftp_open_session(const ConnInfo *info, LogFn log,
                           const SessionCallbacks *cb, char **err);
#endif

/* Shared helpers (session.c) */
/* The password for login attempt number attempt: a supplied one first, then
 * the user. NULL means there is none, or the user gave up. */
char *password_for_attempt(const ConnInfo *info, const SessionCallbacks *cb,
                           const char *user, int attempt);
int net_connect(const char *host, int port, char **err);
void net_set_timeouts(int fd);
void session_logf(Session *s, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
Entry *entry_new(const char *name, guint64 size, gint64 mtime, gboolean is_dir,
                 gboolean is_link);
void entry_free(gpointer p);
/* TRUE when a server-supplied name is a plain file name. Rejecting everything
 * else stops a hostile server from escaping the download directory. */
gboolean name_is_safe(const char *name);

#endif
