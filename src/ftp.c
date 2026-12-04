/* ftp.c - plain FTP client (RFC 959, EPSV/RFC 2428, MLSD/RFC 3659) on raw
 * sockets. Passive mode only; binary transfers only. */
#include "proto.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define BUF_SIZE (64 * 1024)
#define MAX_LISTING (64 * 1024 * 1024)
#define MAX_REPLY (64 * 1024)

typedef struct {
    Session base;
    int fd;
    char rbuf[4096];
    size_t rlen, rpos;
    gboolean has_mlsd;
    gboolean no_epsv;
    gboolean no_size;         /* server lacks SIZE: look in listings instead */
    char *last_reply;
} Ftp;

/* -- control connection --------------------------------------------- */

static int ctrl_getc(Ftp *f)
{
    if (f->rpos == f->rlen) {
        ssize_t n;
        do {
            n = recv(f->fd, f->rbuf, sizeof f->rbuf, 0);
        } while (n < 0 && errno == EINTR);
        if (n <= 0)
            return -1;
        f->rlen = (size_t)n;
        f->rpos = 0;
    }
    return (unsigned char)f->rbuf[f->rpos++];
}

static gboolean ctrl_line(Ftp *f, GString *line)
{
    int c;
    g_string_truncate(line, 0);
    while ((c = ctrl_getc(f)) >= 0) {
        if (c == '\n') {
            if (line->len && line->str[line->len - 1] == '\r')
                g_string_truncate(line, line->len - 1);
            return TRUE;
        }
        if (line->len < MAX_REPLY)
            g_string_append_c(line, (char)c);
    }
    return FALSE;
}

static gboolean is_code(const char *s)
{
    return g_ascii_isdigit(s[0]) && g_ascii_isdigit(s[1]) &&
           g_ascii_isdigit(s[2]);
}

/* Reads a reply, multi-line or not. Returns its code, 0 when the connection
 * failed. The complete text stays in f->last_reply. */
static int read_reply(Ftp *f, char **err)
{
    GString *line = g_string_new(NULL);
    GString *all = g_string_new(NULL);
    int code = 0;

    for (;;) {
        if (!ctrl_line(f, line)) {
            f->base.dead = TRUE;
            if (err && !*err)
                *err = g_strdup("Connection to the server was lost");
            code = 0;
            break;
        }
        if (all->len < MAX_REPLY) {
            if (all->len)
                g_string_append_c(all, '\n');
            g_string_append(all, line->str);
        }
        if (line->len < 3 || !is_code(line->str))
            continue;
        if (code == 0 && line->str[3] == '-') {
            code = -atoi(line->str);     /* inside a multi-line reply */
            continue;
        }
        if (code < 0 && (atoi(line->str) != -code || line->str[3] != ' '))
            continue;
        code = atoi(line->str);
        break;
    }
    g_string_free(line, TRUE);
    g_free(f->last_reply);
    f->last_reply = g_string_free(all, FALSE);
    if (code > 0)
        session_logf(&f->base, "< %s", f->last_reply);
    return code;
}

static gboolean send_raw(Ftp *f, const char *buf, size_t len)
{
    while (len) {
        ssize_t n = send(f->fd, buf, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return FALSE;
        buf += n;
        len -= (size_t)n;
    }
    return TRUE;
}

/* Sends "VERB[ arg]" and reads the reply. A CR or LF in arg would smuggle
 * extra commands onto the control connection, so it is refused. */
static int command(Ftp *f, const char *verb, const char *arg, char **err)
{
    char *line;
    gboolean ok;

    if (arg && strpbrk(arg, "\r\n")) {
        if (err && !*err)
            *err = g_strdup("Path contains a line break");
        return -1;
    }
    session_logf(&f->base, "> %s%s%s", verb, arg ? " " : "",
                 g_str_equal(verb, "PASS") ? "****" : (arg ? arg : ""));
    line = g_strdup_printf("%s%s%s\r\n", verb, arg ? " " : "", arg ? arg : "");
    ok = send_raw(f, line, strlen(line));
    memset(line, 0, strlen(line));
    g_free(line);
    if (!ok) {
        f->base.dead = TRUE;
        if (err && !*err)
            *err = g_strdup("Connection to the server was lost");
        return 0;
    }
    return read_reply(f, err);
}

static void set_reply_err(Ftp *f, char **err)
{
    if (err && !*err)
        *err = g_strdup(f->last_reply ? f->last_reply : "Unexpected reply");
}

/* -- data connection ------------------------------------------------ */

/* The address the server advertises in PASV is deliberately ignored: only the
 * port is used, so a server cannot point us at a third-party host. */
static int data_connect(Ftp *f, int port, char **err)
{
    struct sockaddr_storage ss;
    socklen_t len = sizeof ss;
    int fd;

    if (port <= 0 || port > 65535 ||
        getpeername(f->fd, (struct sockaddr *)&ss, &len) != 0) {
        *err = g_strdup("Server sent an invalid data port");
        return -1;
    }
    if (ss.ss_family == AF_INET)
        ((struct sockaddr_in *)&ss)->sin_port = htons((uint16_t)port);
    else
        ((struct sockaddr_in6 *)&ss)->sin6_port = htons((uint16_t)port);

    fd = socket(ss.ss_family, SOCK_STREAM, 0);
    if (fd < 0) {
        *err = g_strdup_printf("socket: %s", g_strerror(errno));
        return -1;
    }
    net_set_timeouts(fd);
    if (connect(fd, (struct sockaddr *)&ss, len) != 0) {
        *err = g_strdup_printf("Data connection failed: %s", g_strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static int parse_epsv(const char *reply)
{
    const char *p = strchr(reply, '(');
    return p && strlen(p) > 4 ? atoi(p + 4) : -1;
}

static int parse_pasv(const char *reply)
{
    const char *p = strchr(reply, '(');
    int a, b, c, d, hi, lo;

    if (!p) {                   /* some servers omit the parentheses */
        for (p = reply + 3; *p && !g_ascii_isdigit(*p); p++)
            ;
        p--;
    }
    if (sscanf(p + 1, "%d,%d,%d,%d,%d,%d", &a, &b, &c, &d, &hi, &lo) != 6 ||
        hi < 0 || hi > 255 || lo < 0 || lo > 255)
        return -1;
    return hi * 256 + lo;
}

static int data_open(Ftp *f, char **err)
{
    struct sockaddr_storage ss;
    socklen_t len = sizeof ss;
    int code;

    if (!f->no_epsv) {
        code = command(f, "EPSV", NULL, err);
        if (code == 229)
            return data_connect(f, parse_epsv(f->last_reply), err);
        if (code == 0)
            return -1;
        f->no_epsv = TRUE;
    }
    if (getpeername(f->fd, (struct sockaddr *)&ss, &len) == 0 &&
        ss.ss_family != AF_INET) {
        *err = g_strdup("Server does not support EPSV on IPv6");
        return -1;
    }
    code = command(f, "PASV", NULL, err);
    if (code != 227) {
        set_reply_err(f, err);
        return -1;
    }
    return data_connect(f, parse_pasv(f->last_reply), err);
}

/* Opens a data connection and issues a transfer command. Returns the data
 * socket with the preliminary 1xx reply already consumed. */
static int data_command(Ftp *f, const char *verb, const char *arg, char **err)
{
    int fd = data_open(f, err);
    int code;

    if (fd < 0)
        return -1;
    code = command(f, verb, arg, err);
    if (code < 100 || code >= 200) {
        set_reply_err(f, err);
        close(fd);
        return -1;
    }
    return fd;
}

static gboolean data_finish(Ftp *f, int fd, char **err)
{
    int code;
    if (fd >= 0)
        close(fd);
    code = read_reply(f, err);
    if (code < 200 || code >= 300) {
        set_reply_err(f, err);
        return FALSE;
    }
    return TRUE;
}

/* -- directory listing parsers -------------------------------------- */

static gint64 local_time(int y, int mo, int d, int h, int mi, int s)
{
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = s;
    tm.tm_isdst = -1;
    return (gint64)mktime(&tm);
}

static gint64 utc_time(int y, int mo, int d, int h, int mi, int s)
{
    GDateTime *dt = g_date_time_new_utc(y, mo, d, h, mi, s);
    gint64 t = 0;
    if (dt) {
        t = g_date_time_to_unix(dt);
        g_date_time_unref(dt);
    }
    return t;
}

static Entry *parse_mlsd(char *line)
{
    char *name = strchr(line, ' ');
    char *fact, *save = NULL;
    guint64 size = 0;
    gint64 mtime = 0;
    gboolean is_dir = FALSE, is_link = FALSE;

    if (!name)
        return NULL;
    *name++ = 0;
    for (fact = strtok_r(line, ";", &save); fact;
         fact = strtok_r(NULL, ";", &save)) {
        char *eq = strchr(fact, '=');
        if (!eq)
            continue;
        *eq++ = 0;
        if (!g_ascii_strcasecmp(fact, "type")) {
            if (!g_ascii_strcasecmp(eq, "dir"))
                is_dir = TRUE;
            else if (!g_ascii_strcasecmp(eq, "cdir") ||
                     !g_ascii_strcasecmp(eq, "pdir"))
                return NULL;
            else if (!g_ascii_strncasecmp(eq, "OS.unix=sl", 10))
                is_link = TRUE;
        } else if (!g_ascii_strcasecmp(fact, "size")) {
            size = g_ascii_strtoull(eq, NULL, 10);
        } else if (!g_ascii_strcasecmp(fact, "modify")) {
            int y, mo, d, h, mi, s;
            if (sscanf(eq, "%4d%2d%2d%2d%2d%2d", &y, &mo, &d, &h, &mi, &s) == 6)
                mtime = utc_time(y, mo, d, h, mi, s);
        }
    }
    return entry_new(name, size, mtime, is_dir, is_link);
}

static int month_num(const char *s)
{
    static const char *const m[] = { "jan", "feb", "mar", "apr", "may", "jun",
                                     "jul", "aug", "sep", "oct", "nov", "dec" };
    if (strlen(s) != 3)
        return 0;
    for (int i = 0; i < 12; i++)
        if (!g_ascii_strcasecmp(s, m[i]))
            return i + 1;
    return 0;
}

/* Finds the n-th whitespace-separated token and its end. */
static const char *next_token(const char *p, const char **end)
{
    while (*p == ' ' || *p == '\t')
        p++;
    if (!*p)
        return NULL;
    *end = p;
    while (**end && **end != ' ' && **end != '\t')
        (*end)++;
    return p;
}

/* "drwxr-xr-x 2 owner group 4096 Jan  1 12:00 some name". Owner or group may
 * be absent, so the month name is located rather than a fixed column. */
static Entry *parse_unix(const char *line)
{
    const char *p = line, *tok, *end;
    char prev[32] = "", cur[32];
    guint64 size = 0;
    int month = 0, idx = 0;
    char type = line[0];

    if (!strchr("-dl", type))
        return NULL;
    while ((tok = next_token(p, &end))) {
        size_t n = MIN((size_t)(end - tok), sizeof cur - 1);
        memcpy(cur, tok, n);
        cur[n] = 0;
        p = end;
        if (idx >= 3 && prev[0] && g_ascii_isdigit(prev[0]) &&
            (month = month_num(cur))) {
            size = g_ascii_strtoull(prev, NULL, 10);
            break;
        }
        g_strlcpy(prev, cur, sizeof prev);
        idx++;
    }
    if (!month)
        return NULL;

    {
        const char *day_tok, *t_tok, *t_end;
        char tbuf[16];
        int day, h = 0, mi = 0, y;
        gint64 mtime;
        Entry *e;
        char *name, *arrow;
        size_t n;

        if (!(day_tok = next_token(p, &end)))
            return NULL;
        day = atoi(day_tok);
        p = end;
        if (!(t_tok = next_token(p, &t_end)))
            return NULL;
        n = MIN((size_t)(t_end - t_tok), sizeof tbuf - 1);
        memcpy(tbuf, t_tok, n);
        tbuf[n] = 0;
        p = t_end;
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p)
            return NULL;

        if (strchr(tbuf, ':')) {        /* recent: year is implied */
            time_t now = time(NULL);
            struct tm tm;
            localtime_r(&now, &tm);
            sscanf(tbuf, "%d:%d", &h, &mi);
            y = tm.tm_year + 1900;
            mtime = local_time(y, month, day, h, mi, 0);
            if (mtime > (gint64)now + 86400)
                mtime = local_time(y - 1, month, day, h, mi, 0);
        } else {
            mtime = local_time(atoi(tbuf), month, day, 0, 0, 0);
        }

        name = g_strdup(p);
        if (type == 'l' && (arrow = strstr(name, " -> ")))
            *arrow = 0;
        e = entry_new(name, size, mtime, type == 'd', type == 'l');
        g_free(name);
        return e;
    }
}

/* "01-31-24  09:15PM  <DIR>  some name" or "... 1234 some name". */
static Entry *parse_dos(const char *line)
{
    int mo, d, y, h, mi, off = 0;
    char ap[3] = "", third[32];
    const char *p;

    if (sscanf(line, "%d-%d-%d %d:%d%2[AaPpMm] %31s %n", &mo, &d, &y, &h, &mi,
               ap, third, &off) < 7 || !off)
        return NULL;
    p = line + off;
    if (!*p)
        return NULL;
    if (y < 70)
        y += 2000;
    else if (y < 100)
        y += 1900;
    if ((ap[0] == 'P' || ap[0] == 'p') && h < 12)
        h += 12;
    else if ((ap[0] == 'A' || ap[0] == 'a') && h == 12)
        h = 0;
    return entry_new(p, g_ascii_strtoull(third, NULL, 10),
                     local_time(y, mo, d, h, mi, 0),
                     !g_ascii_strcasecmp(third, "<DIR>"), FALSE);
}

/* -- session operations --------------------------------------------- */

static gboolean read_all(Ftp *f, int fd, GString *out, char **err)
{
    char buf[8192];
    ssize_t n;

    for (;;) {
        n = recv(fd, buf, sizeof buf, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n == 0)
            return TRUE;
        if (n < 0) {
            f->base.dead = TRUE;
            *err = g_strdup_printf("Reading listing: %s", g_strerror(errno));
            return FALSE;
        }
        if (out->len + (size_t)n > MAX_LISTING) {
            f->base.dead = TRUE;
            *err = g_strdup("Directory listing is too large");
            return FALSE;
        }
        g_string_append_len(out, buf, n);
    }
}

static GPtrArray *ftp_list(Session *s, const char *path, char **err)
{
    Ftp *f = (Ftp *)s;
    GString *data;
    GPtrArray *out;
    char **lines;
    int fd, code;
    gboolean mlsd = f->has_mlsd;

    /* CWD + bare LIST is the one form that handles spaces everywhere. */
    code = command(f, "CWD", path, err);
    if (code < 200 || code >= 300) {
        set_reply_err(f, err);
        return NULL;
    }
    fd = data_command(f, mlsd ? "MLSD" : "LIST", NULL, err);
    if (fd < 0)
        return NULL;
    data = g_string_new(NULL);
    if (!read_all(f, fd, data, err)) {
        close(fd);
        g_string_free(data, TRUE);
        return NULL;
    }
    if (!data_finish(f, fd, err)) {
        g_string_free(data, TRUE);
        return NULL;
    }

    out = g_ptr_array_new_with_free_func(entry_free);
    lines = g_strsplit(data->str, "\n", -1);
    for (char **l = lines; *l; l++) {
        Entry *e;
        g_strchomp(*l);         /* drop CR; trailing blanks in names are lost
                                   only on servers without MLSD */
        if (!**l)
            continue;
        if (mlsd)
            e = parse_mlsd(*l);
        else if (g_ascii_isdigit(**l))
            e = parse_dos(*l);
        else
            e = parse_unix(*l);
        if (!e)
            continue;
        if (!name_is_safe(e->name)) {
            if (strcmp(e->name, ".") && strcmp(e->name, ".."))
                session_logf(s, "Ignoring unsafe name from server: %s", e->name);
            entry_free(e);
            continue;
        }
        g_ptr_array_add(out, e);
    }
    g_strfreev(lines);
    g_string_free(data, TRUE);

    /* A symlink may point at a directory; only CWD can tell. */
    for (guint i = 0; i < out->len; i++) {
        Entry *e = out->pdata[i];
        if (e->is_link) {
            char *full = g_build_path("/", path, e->name, NULL);
            int rc = command(f, "CWD", full, NULL);
            e->is_dir = rc >= 200 && rc < 300;
            g_free(full);
        }
    }
    return out;
}

static gboolean ftp_download(Session *s, const char *remote, const char *local,
                             ProgressFn cb, void *ud, char **err)
{
    Ftp *f = (Ftp *)s;
    char *buf;
    guint64 done = 0;
    int fd, out;

    out = open(local, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        *err = g_strdup_printf("%s: %s", local, g_strerror(errno));
        return FALSE;
    }
    fd = data_command(f, "RETR", remote, err);
    if (fd < 0) {
        close(out);
        return FALSE;
    }
    buf = g_malloc(BUF_SIZE);
    for (;;) {
        ssize_t n = recv(fd, buf, BUF_SIZE, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n == 0)
            break;
        if (n < 0) {
            s->dead = TRUE;
            *err = g_strdup_printf("Download failed: %s", g_strerror(errno));
            break;
        }
        for (ssize_t w = 0; w < n;) {
            ssize_t m = write(out, buf + w, (size_t)(n - w));
            if (m < 0 && errno == EINTR)
                continue;
            if (m <= 0) {
                *err = g_strdup_printf("%s: %s", local, g_strerror(errno));
                break;
            }
            w += m;
        }
        if (*err)
            break;
        done += (guint64)n;
        if (!cb(done, ud)) {
            *err = g_strdup("Cancelled");
            break;
        }
    }
    g_free(buf);
    if (close(out) != 0 && !*err)
        *err = g_strdup_printf("%s: %s", local, g_strerror(errno));
    if (*err) {
        s->dead = TRUE;         /* the control connection is out of sync */
        close(fd);
        return FALSE;
    }
    return data_finish(f, fd, err);
}

static gboolean ftp_upload(Session *s, const char *local, const char *remote,
                           ProgressFn cb, void *ud, char **err)
{
    Ftp *f = (Ftp *)s;
    char *buf;
    guint64 done = 0;
    int fd, in;

    in = open(local, O_RDONLY);
    if (in < 0) {
        *err = g_strdup_printf("%s: %s", local, g_strerror(errno));
        return FALSE;
    }
    fd = data_command(f, "STOR", remote, err);
    if (fd < 0) {
        close(in);
        return FALSE;
    }
    buf = g_malloc(BUF_SIZE);
    for (;;) {
        ssize_t n = read(in, buf, BUF_SIZE);
        if (n < 0 && errno == EINTR)
            continue;
        if (n == 0)
            break;
        if (n < 0) {
            *err = g_strdup_printf("%s: %s", local, g_strerror(errno));
            break;
        }
        for (ssize_t w = 0; w < n;) {
            ssize_t m = send(fd, buf + w, (size_t)(n - w), MSG_NOSIGNAL);
            if (m < 0 && errno == EINTR)
                continue;
            if (m <= 0) {
                *err = g_strdup_printf("Upload failed: %s", g_strerror(errno));
                break;
            }
            w += m;
        }
        if (*err)
            break;
        done += (guint64)n;
        if (!cb(done, ud)) {
            *err = g_strdup("Cancelled");
            break;
        }
    }
    g_free(buf);
    close(in);
    if (*err) {
        s->dead = TRUE;
        close(fd);
        return FALSE;
    }
    return data_finish(f, fd, err);
}

static void ftp_make_dir(Session *s, const char *path)
{
    command((Ftp *)s, "MKD", path, NULL);
}

static gboolean simple_command(Session *s, const char *verb, const char *path,
                               char **err)
{
    Ftp *f = (Ftp *)s;
    int code = command(f, verb, path, err);

    if (code < 200 || code >= 300) {
        set_reply_err(f, err);
        return FALSE;
    }
    return TRUE;
}

static gboolean ftp_remove_file(Session *s, const char *path, char **err)
{
    return simple_command(s, "DELE", path, err);
}

static gboolean ftp_remove_dir(Session *s, const char *path, char **err)
{
    /* Some servers won't remove the directory they consider current, and
     * listing it just made it current. */
    char *parent = g_path_get_dirname(path);
    command((Ftp *)s, "CWD", parent, NULL);
    g_free(parent);
    return simple_command(s, "RMD", path, err);
}

/* "213 20261204083000" (RFC 3659 MDTM, always UTC), or 0 */
static gint64 ftp_mdtm(Ftp *f, const char *path)
{
    int y, mo, d, h, mi, sec;
    int code = command(f, "MDTM", path, NULL);

    if (code == 213 && f->last_reply &&
        sscanf(f->last_reply + 4, "%4d%2d%2d%2d%2d%2d", &y, &mo, &d, &h, &mi,
               &sec) == 6)
        return utc_time(y, mo, d, h, mi, sec);
    return 0;
}

static int ftp_stat(Session *s, const char *path, guint64 *size, gint64 *mtime)
{
    Ftp *f = (Ftp *)s;
    char *dir, *base;
    GPtrArray *list;
    int found = 0;

    *size = 0;
    *mtime = 0;
    if (!f->no_size) {
        int code = command(f, "SIZE", path, NULL);

        if (code == 0 || code == -1)
            return -1;
        if (code == 213 && f->last_reply) {
            *size = g_ascii_strtoull(f->last_reply + 4, NULL, 10);
            *mtime = ftp_mdtm(f, path);
            return s->dead ? -1 : 1;
        }
        /* 550 means no such file (or a folder) on servers that know SIZE */
        if (code == 550)
            return 0;
        f->no_size = TRUE;
    }

    /* No SIZE: look for the name in its folder's listing. */
    dir = g_path_get_dirname(path);
    base = g_path_get_basename(path);
    {
        char *err = NULL;
        list = ftp_list(s, dir, &err);
        g_free(err);
    }
    if (!list) {
        found = s->dead ? -1 : 0;   /* a missing folder holds no file */
    } else {
        for (guint i = 0; i < list->len; i++) {
            Entry *e = list->pdata[i];
            if (!e->is_dir && !strcmp(e->name, base)) {
                *size = e->size;
                *mtime = e->mtime;
                found = 1;
                break;
            }
        }
        g_ptr_array_unref(list);
    }
    g_free(dir);
    g_free(base);
    return found;
}

static gboolean ftp_ping(Session *s)
{
    int code = command((Ftp *)s, "NOOP", NULL, NULL);
    return code >= 200 && code < 300;
}

static void ftp_close(Session *s)
{
    Ftp *f = (Ftp *)s;
    if (f->fd >= 0) {
        if (!s->dead)
            command(f, "QUIT", NULL, NULL);
        close(f->fd);
    }
    g_free(f->last_reply);
    g_free(s->home);
    g_free(f);
}

static const SessionOps ftp_ops = {
    ftp_list, ftp_download, ftp_upload, ftp_make_dir, ftp_remove_file,
    ftp_remove_dir, ftp_stat, ftp_ping, ftp_close
};

/* "257 "/some ""quoted"" dir" is current directory" */
static char *parse_pwd(const char *reply)
{
    const char *p = strchr(reply, '"');
    GString *out;

    if (!p)
        return g_strdup("/");
    out = g_string_new(NULL);
    for (p++; *p; p++) {
        if (*p == '"') {
            if (p[1] != '"')
                break;
            p++;
        }
        g_string_append_c(out, *p);
    }
    return g_string_free(out, FALSE);
}

/* Up to three attempts, asking only because the server said it needs one. An
 * anonymous login sends an empty password rather than bothering anyone. */
static int log_in(Ftp *f, const ConnInfo *info, const SessionCallbacks *cb,
                  const char *user, gboolean anonymous, char **err)
{
    int code = command(f, "USER", user, err);

    for (int i = 0; i < 3 && (code == 331 || code == 332); i++) {
        char *secret = anonymous ? g_strdup(info->pass ? info->pass : "")
                                 : password_for_attempt(info, cb, user, i);
        if (!secret)
            break;
        code = command(f, "PASS", secret, err);
        memset(secret, 0, strlen(secret));
        g_free(secret);
        if (code != 530 || anonymous)
            break;
        if (i < 2 && (code = command(f, "USER", user, err)) == 0)
            break;
    }
    return code;
}

Session *ftp_open(const ConnInfo *info, LogFn log, const SessionCallbacks *cb,
                  char **err)
{
    Ftp *f = g_new0(Ftp, 1);
    const char *user = info->user && *info->user ? info->user : "anonymous";
    int code;

    f->base.ops = &ftp_ops;
    f->base.log = log;
    f->base.log_ud = cb->ud;
    f->fd = net_connect(info->host, info->port, err);
    if (f->fd < 0)
        goto fail;

    code = read_reply(f, err);
    if (code != 220) {
        set_reply_err(f, err);
        goto fail;
    }
    code = log_in(f, info, cb, user, !(info->user && *info->user), err);
    if (code < 200 || code >= 300) {
        set_reply_err(f, err);
        goto fail;
    }

    code = command(f, "FEAT", NULL, NULL);
    if (code >= 200 && code < 300 && f->last_reply) {
        char *up = g_ascii_strup(f->last_reply, -1);
        f->has_mlsd = strstr(up, "MLSD") != NULL;
        if (strstr(up, "UTF8"))
            command(f, "OPTS", "UTF8 ON", NULL);
        g_free(up);
    }
    code = command(f, "TYPE", "I", err);
    if (code < 200 || code >= 300) {
        set_reply_err(f, err);
        goto fail;
    }
    code = command(f, "PWD", NULL, err);
    if (code != 257) {
        set_reply_err(f, err);
        goto fail;
    }
    f->base.home = parse_pwd(f->last_reply);
    return &f->base;

fail:
    f->base.dead = TRUE;
    ftp_close(&f->base);
    return NULL;
}
