/* session.c - helpers shared by the FTP and SFTP backends. */
#include "proto.h"

#include <errno.h>
#include <netdb.h>
#include <stdarg.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

Session *session_open(const ConnInfo *info, LogFn log,
                      const SessionCallbacks *cb, char **err)
{
    if (info->proto == PROTO_FTP)
        return ftp_open(info, log, cb, err);
#ifdef HAVE_SFTP
    return sftp_open_session(info, log, cb, err);
#else
    (void)cb;
    *err = g_strdup("This build has no SFTP support");
    return NULL;
#endif
}

char *password_for_attempt(const ConnInfo *info, const SessionCallbacks *cb,
                           const char *user, int attempt)
{
    gboolean have = info->pass && *info->pass;

    if (have && attempt == 0)
        return g_strdup(info->pass);
    if (!cb->password)
        return NULL;
    return cb->password(info->host, user, attempt > 0, cb->ud);
}

void net_set_timeouts(int fd)
{
    struct timeval tv = { NET_TIMEOUT_SECS, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    /* On Linux SO_SNDTIMEO also bounds connect(). */
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

int net_connect(const char *host, int port, char **err)
{
    struct addrinfo hints, *res = NULL, *ai;
    char service[16];
    int fd = -1, saved = 0, rc;

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    g_snprintf(service, sizeof service, "%d", port);

    rc = getaddrinfo(host, service, &hints, &res);
    if (rc != 0) {
        *err = g_strdup_printf("Cannot resolve %s: %s", host, gai_strerror(rc));
        return -1;
    }
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            saved = errno;
            continue;
        }
        net_set_timeouts(fd);
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
            break;
        saved = errno;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0)
        *err = g_strdup_printf("Cannot connect to %s:%d: %s", host, port,
                               g_strerror(saved));
    return fd;
}

void session_logf(Session *s, const char *fmt, ...)
{
    va_list ap;
    char *msg;

    va_start(ap, fmt);
    msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    s->log(msg, s->log_ud);
    g_free(msg);
}

Entry *entry_new(const char *name, guint64 size, gint64 mtime, gboolean is_dir,
                 gboolean is_link)
{
    Entry *e = g_new0(Entry, 1);
    e->name = g_strdup(name);
    e->size = size;
    e->mtime = mtime;
    e->is_dir = is_dir;
    e->is_link = is_link;
    return e;
}

void entry_free(gpointer p)
{
    Entry *e = p;
    if (e) {
        g_free(e->name);
        g_free(e);
    }
}

gboolean name_is_safe(const char *name)
{
    return *name && strcmp(name, ".") != 0 && strcmp(name, "..") != 0 &&
           !strpbrk(name, "/\\\r\n");
}
