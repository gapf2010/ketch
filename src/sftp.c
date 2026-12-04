/* sftp.c - SFTP backend on libssh2, used in blocking mode.
 *
 * Host keys are pinned: the SHA-256 fingerprint of each server is kept in
 * ~/.config/ketch/known_hosts. New keys need the user's approval; a changed
 * key aborts the connection, because that is what an interception looks like.
 *
 * Login follows ssh(1): ssh-agent, then the private keys in ~/.ssh (or the
 * IdentityFile entries of ~/.ssh/config), then a password, which is requested
 * only if the server takes one. A key saved for a host replaces the search.
 */
#include "proto.h"

#include <errno.h>
#include <fcntl.h>
#include <libssh2.h>
#include <libssh2_sftp.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define BUF_SIZE (128 * 1024)

typedef struct {
    Session base;
    int fd;
    LIBSSH2_SESSION *ssh;
    LIBSSH2_SFTP *sftp;
} Sftp;

static char *ssh_error(Sftp *f, const char *what)
{
    char *msg = NULL;
    int rc = libssh2_session_last_error(f->ssh, &msg, NULL, 0);

    if (rc == LIBSSH2_ERROR_SFTP_PROTOCOL && f->sftp) {
        unsigned long st = libssh2_sftp_last_error(f->sftp);
        const char *txt = st == 2 ? "No such file or directory"
                        : st == 3 ? "Permission denied"
                        : st == 4 ? "Operation failed"
                                  : "SFTP error";
        return g_strdup_printf("%s: %s", what, txt);
    }
    /* Anything but a server status means the transport is unusable. */
    f->base.dead = TRUE;
    return g_strdup_printf("%s: %s", what, msg ? msg : "unknown error");
}

/* -- host key pinning ----------------------------------------------- */

static char *known_hosts_path(void)
{
    return g_build_filename(g_get_user_config_dir(), "ketch", "known_hosts",
                            NULL);
}

/* Returns 1 for a match, 0 for an unknown host, -1 for a changed key. */
static int known_lookup(const char *id, const char *fingerprint)
{
    char *path = known_hosts_path();
    char *data = NULL;
    int result = 0;

    if (g_file_get_contents(path, &data, NULL, NULL)) {
        char **lines = g_strsplit(data, "\n", -1);
        for (char **l = lines; *l; l++) {
            char *sp = strchr(*l, ' ');
            if (!sp)
                continue;
            *sp = 0;
            if (!strcmp(*l, id))
                result = strcmp(sp + 1, fingerprint) ? -1 : 1;
            if (result)
                break;
        }
        g_strfreev(lines);
        g_free(data);
    }
    g_free(path);
    return result;
}

static void known_add(const char *id, const char *fingerprint)
{
    char *path = known_hosts_path();
    char *dir = g_path_get_dirname(path);
    FILE *fp;

    g_mkdir_with_parents(dir, 0700);
    fp = fopen(path, "a");
    if (fp) {
        fchmod(fileno(fp), 0600);
        fprintf(fp, "%s %s\n", id, fingerprint);
        fclose(fp);
    }
    g_free(dir);
    g_free(path);
}

static gboolean verify_host(Sftp *f, const ConnInfo *info, HostKeyFn hostkey,
                            void *ud, char **err)
{
    const char *hash = libssh2_hostkey_hash(f->ssh, LIBSSH2_HOSTKEY_HASH_SHA256);
    char *b64, *fingerprint, *id;
    gboolean ok = FALSE;
    size_t n;
    int state;

    if (!hash) {
        *err = g_strdup("Could not read the server's host key");
        return FALSE;
    }
    b64 = g_base64_encode((const guchar *)hash, 32);
    n = strlen(b64);
    while (n && b64[n - 1] == '=')
        b64[--n] = 0;
    fingerprint = g_strdup_printf("SHA256:%s", b64);
    g_free(b64);
    id = g_strdup_printf("%s:%d", info->host, info->port);

    state = known_lookup(id, fingerprint);
    if (state > 0) {
        ok = TRUE;
    } else if (state < 0) {
        char *path = known_hosts_path();
        *err = g_strdup_printf(
            "HOST KEY CHANGED for %s (now %s). This can mean someone is "
            "intercepting the connection. If the change is legitimate, delete "
            "the old line from %s.", id, fingerprint, path);
        g_free(path);
    } else if (hostkey(info->host, info->port, fingerprint, ud)) {
        known_add(id, fingerprint);
        ok = TRUE;
    } else {
        *err = g_strdup("Host key rejected");
    }
    session_logf(&f->base, "Host key %s %s", fingerprint,
                 ok ? "accepted" : "NOT accepted");
    g_free(id);
    g_free(fingerprint);
    return ok;
}

/* -- ~/.ssh/config ---------------------------------------------------- */

typedef struct {
    char *user;
    GPtrArray *identities;      /* paths from IdentityFile */
    gboolean identities_only;
    gboolean identities_only_set;
    gboolean no_identity;       /* "IdentityFile none" */
} SshConfig;

static gboolean host_matches(const char *patterns, const char *host)
{
    char **tok = g_strsplit_set(patterns, " \t", -1);
    gboolean hit = FALSE, negated = FALSE;

    for (char **t = tok; *t; t++) {
        if (!**t)
            continue;
        if (**t == '!') {
            if (g_pattern_match_simple(*t + 1, host))
                negated = TRUE;
        } else if (g_pattern_match_simple(*t, host)) {
            hit = TRUE;
        }
    }
    g_strfreev(tok);
    return hit && !negated;
}

/* Expands ~ and the %d %h %u %% tokens. Returns NULL for tokens that need
 * information Ketch doesn't have. */
static char *expand_identity(const char *value, const char *host)
{
    GString *out = g_string_new(NULL);
    const char *p = value;

    if (g_str_has_prefix(p, "~/")) {
        g_string_append(out, g_get_home_dir());
        p++;
    } else if (*p != '/' && *p != '%') {
        g_string_append_printf(out, "%s/", g_get_home_dir());
    }
    for (; *p; p++) {
        if (*p != '%') {
            g_string_append_c(out, *p);
            continue;
        }
        p++;
        if (*p == 'd')
            g_string_append(out, g_get_home_dir());
        else if (*p == 'h')
            g_string_append(out, host);
        else if (*p == 'u')
            g_string_append(out, g_get_user_name());
        else if (*p == '%')
            g_string_append_c(out, '%');
        else {
            g_string_free(out, TRUE);
            return NULL;
        }
    }
    return g_string_free(out, FALSE);
}

/* Reads only what login needs. As in ssh, the first value wins, except for
 * IdentityFile, which accumulates. "Match" blocks are skipped. */
static void ssh_config_read(SshConfig *cfg, const char *host)
{
    char *path = g_build_filename(g_get_home_dir(), ".ssh", "config", NULL);
    char *data = NULL;
    gboolean active = TRUE;

    cfg->identities = g_ptr_array_new_with_free_func(g_free);
    if (g_file_get_contents(path, &data, NULL, NULL)) {
        char **lines = g_strsplit(data, "\n", -1);

        for (char **l = lines; *l; l++) {
            char *key = g_strstrip(*l), *val;
            size_t n;

            if (!*key || *key == '#')
                continue;
            n = strcspn(key, " \t=");
            if (!key[n])
                continue;
            val = key + n + 1;
            key[n] = 0;
            val += strspn(val, " \t=");
            n = strlen(val);
            if (n >= 2 && val[0] == '"' && val[n - 1] == '"') {
                val[n - 1] = 0;
                val++;
            }

            if (!g_ascii_strcasecmp(key, "Host")) {
                active = host_matches(val, host);
            } else if (!g_ascii_strcasecmp(key, "Match")) {
                active = FALSE;
            } else if (!active) {
                continue;
            } else if (!g_ascii_strcasecmp(key, "User")) {
                if (!cfg->user)
                    cfg->user = g_strdup(val);
            } else if (!g_ascii_strcasecmp(key, "IdentitiesOnly")) {
                if (!cfg->identities_only_set) {
                    cfg->identities_only_set = TRUE;
                    cfg->identities_only = !g_ascii_strcasecmp(val, "yes");
                }
            } else if (!g_ascii_strcasecmp(key, "IdentityFile")) {
                char *file;
                if (!g_ascii_strcasecmp(val, "none"))
                    cfg->no_identity = TRUE;
                else if ((file = expand_identity(val, host)))
                    g_ptr_array_add(cfg->identities, file);
            }
        }
        g_strfreev(lines);
        g_free(data);
    }
    g_free(path);
}

static void ssh_config_clear(SshConfig *cfg)
{
    g_free(cfg->user);
    g_ptr_array_unref(cfg->identities);
}

/* -- authentication ------------------------------------------------- */

typedef enum { AUTH_OK, AUTH_NEXT, AUTH_LOST } AuthResult;

typedef struct {
    Sftp *f;
    const char *user;
    GString *tried;
    const ConnInfo *info;
    const SessionCallbacks *cb;
} Auth;

static void kbd_cb(const char *name, int name_len, const char *inst,
                   int inst_len, int n_prompts,
                   const LIBSSH2_USERAUTH_KBDINT_PROMPT *prompts,
                   LIBSSH2_USERAUTH_KBDINT_RESPONSE *responses, void **abstract)
{
    const char *pass = *(const char **)abstract;
    (void)name; (void)name_len; (void)inst; (void)inst_len; (void)prompts;
    for (int i = 0; i < n_prompts; i++) {
        /* libssh2 releases this with its allocator, which defaults to free() */
        responses[i].text = strdup(pass);
        responses[i].length = (unsigned)strlen(pass);
    }
}

/* Servers disconnect after MaxAuthTries failures, and nothing more can be
 * tried on this connection then. libssh2 reports that with the same code as a
 * rejected key, so the socket itself is checked. */
static gboolean connection_lost(Sftp *f, int rc)
{
    char c;
    ssize_t n = recv(f->fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);

    return rc == LIBSSH2_ERROR_TIMEOUT || n == 0 ||
           (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK);
}

static void note_tried(Auth *a, const char *what)
{
    g_string_append_printf(a->tried, "%s%s", a->tried->len ? ", " : "", what);
}

/* The key inside a .pub file, or NULL. */
static guchar *read_pub_blob(const char *pub_path, gsize *len)
{
    char *data = NULL;
    guchar *blob = NULL;

    *len = 0;
    if (g_file_get_contents(pub_path, &data, NULL, NULL)) {
        char **fields = g_strsplit_set(g_strstrip(data), " \t", 3);

        if (fields[0] && fields[1])
            blob = g_base64_decode(fields[1], len);
        if (!*len)
            g_clear_pointer(&blob, g_free);
        g_strfreev(fields);
        g_free(data);
    }
    return blob;
}

/* With only_blob set, tries just that key, so a saved key that is unlocked in
 * the agent needs no passphrase. */
static AuthResult try_agent(Auth *a, const guchar *only_blob, gsize only_len)
{
    Sftp *f = a->f;
    LIBSSH2_AGENT *agent = libssh2_agent_init(f->ssh);
    struct libssh2_agent_publickey *id = NULL, *prev = NULL;
    AuthResult result = AUTH_NEXT;
    gboolean tried = FALSE;

    if (!agent)
        return AUTH_NEXT;
    if (libssh2_agent_connect(agent) != 0) {
        session_logf(&f->base, "No ssh-agent available");
    } else {
        if (libssh2_agent_list_identities(agent) == 0) {
            while (libssh2_agent_get_identity(agent, &id, prev) == 0) {
                int rc;

                prev = id;
                if (only_blob && (id->blob_len != only_len ||
                                  memcmp(id->blob, only_blob, only_len)))
                    continue;
                tried = TRUE;
                session_logf(&f->base, "Trying agent key %s",
                             id->comment ? id->comment : "");
                rc = libssh2_agent_userauth(agent, a->user, id);
                if (rc == 0) {
                    result = AUTH_OK;
                    break;
                }
                if (connection_lost(f, rc)) {
                    result = AUTH_LOST;
                    break;
                }
            }
            if (tried)
                note_tried(a, "ssh-agent");
        }
        libssh2_agent_disconnect(agent);
    }
    libssh2_agent_free(agent);
    return result;
}

/* An encrypted key is recognised without decrypting it: PEM keys say so in
 * their armour, and OpenSSH keys name their cipher near the start. */
static gboolean key_is_encrypted(const char *path)
{
    static const char magic[] = "openssh-key-v1";    /* NUL is part of it */
    char *data = NULL;
    gsize len = 0;
    gboolean enc = FALSE;

    if (!g_file_get_contents(path, &data, &len, NULL))
        return FALSE;
    if (strstr(data, "ENCRYPTED")) {
        enc = TRUE;
    } else if (strstr(data, "BEGIN OPENSSH PRIVATE KEY")) {
        /* Only the head is needed; 76 characters decode to 57 bytes. */
        const char *b = strchr(data, '\n');
        char head[77] = "";
        gsize n = 0;
        guchar *bin;

        if (b) {
            size_t i = 0;
            for (b++; *b && i < 76; b++)
                if (*b != '\n' && *b != '\r')
                    head[i++] = *b;
            head[i & ~3u] = 0;
            bin = g_base64_decode(head, &n);
            if (n > sizeof magic + 4 && !memcmp(bin, magic, sizeof magic)) {
                const guchar *c = bin + sizeof magic;
                guint32 cl = (guint32)c[0] << 24 | c[1] << 16 | c[2] << 8 | c[3];
                enc = !(cl == 4 && n >= sizeof magic + 8 &&
                        !memcmp(c + 4, "none", 4));
            }
            g_free(bin);
        }
    }
    memset(data, 0, len);
    g_free(data);
    return enc;
}

/* Called by libssh2 only once the server has accepted the public key. */
static int probe_sign(LIBSSH2_SESSION *session, unsigned char **sig,
                      size_t *sig_len, const unsigned char *data,
                      size_t data_len, void **abstract)
{
    (void)session; (void)sig; (void)sig_len; (void)data; (void)data_len;
    *(gboolean *)*abstract = TRUE;
    return -1;                  /* nothing is signed: this was only a question */
}

/* Asks whether the server would take the key in a .pub file, so that no
 * passphrase is requested for a key it would refuse anyway. Assumes yes when
 * the file can't be used for the question. */
static gboolean server_accepts(Auth *a, const char *pub_path)
{
    gboolean accepted = FALSE;
    void *abstract = &accepted;
    gsize len;
    guchar *blob = read_pub_blob(pub_path, &len);

    if (!blob)
        return TRUE;
    libssh2_userauth_publickey(a->f->ssh, a->user, blob, len, probe_sign,
                               &abstract);
    g_free(blob);
    return accepted;
}

static gboolean key_is_private_to_user(const char *path)
{
    GStatBuf st;
    return g_stat(path, &st) == 0 && !(st.st_mode & 077);
}

static AuthResult try_key_file(Auth *a, const char *path)
{
    Sftp *f = a->f;
    char *pub = g_strconcat(path, ".pub", NULL);
    const char *pub_arg = g_file_test(pub, G_FILE_TEST_EXISTS) ? pub : NULL;
    AuthResult result = AUTH_NEXT;
    gboolean encrypted, retry = FALSE;
    int rc;

    if (g_access(path, R_OK) != 0)
        goto out;
    if (!key_is_private_to_user(path)) {
        /* ssh refuses these too: anyone else could have copied the key. */
        session_logf(&f->base, "Ignoring %s: other users can read it "
                     "(fix with chmod 600)", path);
        goto out;
    }
    session_logf(&f->base, "Trying key %s", path);
    note_tried(a, path);
    encrypted = key_is_encrypted(path);

    if (!encrypted) {
        rc = libssh2_userauth_publickey_fromfile(f->ssh, a->user, pub_arg, path,
                                                 "");
        if (rc == 0)
            result = AUTH_OK;
        else if (connection_lost(f, rc))
            result = AUTH_LOST;
        else if (rc == LIBSSH2_ERROR_FILE)
            session_logf(&f->base, "Cannot use %s: unsupported or damaged key "
                         "file", path);
        goto out;
    }
    if (pub_arg && !server_accepts(a, pub)) {
        if (connection_lost(f, 0))
            result = AUTH_LOST;
        goto out;
    }

    /* The public key is taken from the private file here on purpose: a wrong
     * passphrase then fails early with LIBSSH2_ERROR_FILE. */
    for (int i = 0; a->cb->passphrase && i < 3; i++) {
        char *secret = a->cb->passphrase(path, retry, a->cb->ud);

        if (!secret)
            break;
        rc = libssh2_userauth_publickey_fromfile(f->ssh, a->user, NULL, path,
                                                 secret);
        memset(secret, 0, strlen(secret));
        g_free(secret);
        if (rc == 0) {
            result = AUTH_OK;
            break;
        }
        if (connection_lost(f, rc)) {
            result = AUTH_LOST;
            break;
        }
        if (rc != LIBSSH2_ERROR_FILE)   /* decrypted, but the server said no */
            break;
        session_logf(&f->base, "Wrong passphrase for %s", path);
        retry = TRUE;
    }
out:
    g_free(pub);
    return result;
}

/* A key chosen for this host is the only one offered, like ssh -i with
 * IdentitiesOnly: servers count every key they are shown as a login attempt. */
static AuthResult try_chosen_key(Auth *a, const char *path)
{
    char *pub = g_strconcat(path, ".pub", NULL);
    gsize len;
    guchar *blob = read_pub_blob(pub, &len);
    AuthResult r = AUTH_NEXT;

    g_free(pub);
    if (blob) {
        r = try_agent(a, blob, len);
        g_free(blob);
    }
    if (r != AUTH_NEXT)
        return r;
    if (g_access(path, R_OK) != 0) {
        session_logf(&a->f->base, "Cannot read key %s: %s", path,
                     g_strerror(errno));
        return AUTH_NEXT;
    }
    return try_key_file(a, path);
}

static AuthResult try_keys(Auth *a, const SshConfig *cfg)
{
    static const char *const defaults[] = { "id_ed25519", "id_ecdsa", "id_rsa" };
    AuthResult r = AUTH_NEXT;

    if (a->info->key_path && *a->info->key_path)
        return try_chosen_key(a, a->info->key_path);
    if (!cfg->identities_only && (r = try_agent(a, NULL, 0)) != AUTH_NEXT)
        return r;
    for (guint i = 0; i < cfg->identities->len; i++)
        if ((r = try_key_file(a, cfg->identities->pdata[i])) != AUTH_NEXT)
            return r;
    if (cfg->identities->len || cfg->no_identity)
        return AUTH_NEXT;
    for (gsize i = 0; i < G_N_ELEMENTS(defaults); i++) {
        char *path = g_build_filename(g_get_home_dir(), ".ssh", defaults[i],
                                      NULL);
        r = try_key_file(a, path);
        g_free(path);
        if (r != AUTH_NEXT)
            return r;
    }
    return AUTH_NEXT;
}

/* Reached only when no key worked, and only if the server takes passwords. */
static AuthResult try_password(Auth *a, const char *methods)
{
    Sftp *f = a->f;
    gboolean password = strstr(methods, "password") != NULL;
    gboolean kbd = strstr(methods, "keyboard-interactive") != NULL;

    if (!password && !kbd)
        return AUTH_NEXT;
    for (int i = 0; i < 3; i++) {
        char *secret = password_for_attempt(a->info, a->cb, a->user, i);
        int rc;

        if (!secret)
            return AUTH_NEXT;
        if (i == 0)
            note_tried(a, password ? "password" : "keyboard-interactive");
        if (password) {
            rc = libssh2_userauth_password(f->ssh, a->user, secret);
        } else {
            void **abstract = libssh2_session_abstract(f->ssh);
            *abstract = secret;
            rc = libssh2_userauth_keyboard_interactive(f->ssh, a->user, kbd_cb);
        }
        memset(secret, 0, strlen(secret));
        g_free(secret);
        if (rc == 0)
            return AUTH_OK;
        if (connection_lost(f, rc))
            return AUTH_LOST;
        session_logf(&f->base, "Login with that password failed");
    }
    return AUTH_NEXT;
}

static gboolean authenticate(Sftp *f, const ConnInfo *info, const char *user,
                             const SshConfig *cfg, const SessionCallbacks *cb,
                             char **err)
{
    GString *tried = g_string_new(NULL);
    Auth a = { f, user, tried, info, cb };
    AuthResult r = AUTH_NEXT;
    gboolean ok = FALSE;
    char *methods;

    methods = libssh2_userauth_list(f->ssh, user, (unsigned)strlen(user));
    if (!methods) {
        if (libssh2_userauth_authenticated(f->ssh))
            ok = TRUE;
        else
            *err = ssh_error(f, "Authentication");
        goto out;
    }
    session_logf(&f->base, "Server offers: %s", methods);

    /* libssh2 owns methods and may reuse it during the attempts below. */
    methods = g_strdup(methods);
    if (strstr(methods, "publickey"))
        r = try_keys(&a, cfg);
    if (r == AUTH_NEXT)
        r = try_password(&a, methods);
    g_free(methods);

    if (r == AUTH_OK) {
        ok = TRUE;
    } else if (r == AUTH_LOST) {
        f->base.dead = TRUE;
        *err = g_strdup("The server closed the connection during login. It may "
                        "limit login attempts (MaxAuthTries); too many keys in "
                        "ssh-agent can cause this.");
    } else {
        *err = g_strdup_printf("Authentication failed for user %s (tried: %s)",
                               user, tried->len ? tried->str
                               : "nothing; no key found and no password given");
    }
out:
    g_string_free(tried, TRUE);
    return ok;
}

/* -- session operations --------------------------------------------- */

static GPtrArray *sftp_list(Session *s, const char *path, char **err)
{
    Sftp *f = (Sftp *)s;
    LIBSSH2_SFTP_HANDLE *dir = libssh2_sftp_opendir(f->sftp, path);
    GPtrArray *out;
    char name[1024];

    if (!dir) {
        *err = ssh_error(f, path);
        return NULL;
    }
    out = g_ptr_array_new_with_free_func(entry_free);
    for (;;) {
        LIBSSH2_SFTP_ATTRIBUTES a;
        gboolean is_dir, is_link;
        int rc;

        memset(&a, 0, sizeof a);
        rc = libssh2_sftp_readdir(dir, name, sizeof name - 1, &a);
        if (rc == 0)
            break;
        if (rc < 0) {
            *err = ssh_error(f, path);
            g_ptr_array_unref(out);
            libssh2_sftp_closedir(dir);
            return NULL;
        }
        name[rc] = 0;
        if (!name_is_safe(name)) {
            if (strcmp(name, ".") && strcmp(name, ".."))
                session_logf(s, "Ignoring unsafe name from server: %s", name);
            continue;
        }
        is_link = (a.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
                  LIBSSH2_SFTP_S_ISLNK(a.permissions);
        is_dir = (a.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
                 LIBSSH2_SFTP_S_ISDIR(a.permissions);
        if (is_link) {
            char *full = g_build_path("/", path, name, NULL);
            LIBSSH2_SFTP_ATTRIBUTES t;
            memset(&t, 0, sizeof t);
            if (libssh2_sftp_stat(f->sftp, full, &t) == 0) {
                is_dir = LIBSSH2_SFTP_S_ISDIR(t.permissions);
                a.filesize = t.filesize;
                a.mtime = t.mtime;
            }
            g_free(full);
        }
        g_ptr_array_add(out, entry_new(name, a.filesize, (gint64)a.mtime,
                                       is_dir, is_link));
    }
    libssh2_sftp_closedir(dir);
    return out;
}

static gboolean sftp_download(Session *s, const char *remote, const char *local,
                              ProgressFn cb, void *ud, char **err)
{
    Sftp *f = (Sftp *)s;
    LIBSSH2_SFTP_HANDLE *h;
    char *buf;
    guint64 done = 0;
    int out;

    out = open(local, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        *err = g_strdup_printf("%s: %s", local, g_strerror(errno));
        return FALSE;
    }
    h = libssh2_sftp_open(f->sftp, remote, LIBSSH2_FXF_READ, 0);
    if (!h) {
        *err = ssh_error(f, remote);
        close(out);
        return FALSE;
    }
    buf = g_malloc(BUF_SIZE);
    for (;;) {
        ssize_t n = libssh2_sftp_read(h, buf, BUF_SIZE);
        if (n == 0)
            break;
        if (n < 0) {
            *err = ssh_error(f, remote);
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
    libssh2_sftp_close(h);
    return *err == NULL;
}

static gboolean sftp_upload(Session *s, const char *local, const char *remote,
                            ProgressFn cb, void *ud, char **err)
{
    Sftp *f = (Sftp *)s;
    LIBSSH2_SFTP_HANDLE *h;
    char *buf;
    guint64 done = 0;
    int in;

    in = open(local, O_RDONLY);
    if (in < 0) {
        *err = g_strdup_printf("%s: %s", local, g_strerror(errno));
        return FALSE;
    }
    h = libssh2_sftp_open(f->sftp, remote,
                          LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT |
                          LIBSSH2_FXF_TRUNC, 0644);
    if (!h) {
        *err = ssh_error(f, remote);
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
            ssize_t m = libssh2_sftp_write(h, buf + w, (size_t)(n - w));
            if (m < 0) {
                *err = ssh_error(f, remote);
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
    /* The close acknowledges buffered writes, so its failure is a failure. */
    if (libssh2_sftp_close(h) != 0 && !*err)
        *err = ssh_error(f, remote);
    return *err == NULL;
}

static void sftp_make_dir(Session *s, const char *path)
{
    libssh2_sftp_mkdir(((Sftp *)s)->sftp, path, 0755);
}

static gboolean sftp_remove_file(Session *s, const char *path, char **err)
{
    Sftp *f = (Sftp *)s;

    if (libssh2_sftp_unlink(f->sftp, path) == 0)
        return TRUE;
    *err = ssh_error(f, path);
    return FALSE;
}

static gboolean sftp_remove_dir(Session *s, const char *path, char **err)
{
    Sftp *f = (Sftp *)s;

    if (libssh2_sftp_rmdir(f->sftp, path) == 0)
        return TRUE;
    *err = ssh_error(f, path);
    return FALSE;
}

static int sftp_stat(Session *s, const char *path, guint64 *size,
                     gint64 *mtime)
{
    Sftp *f = (Sftp *)s;
    LIBSSH2_SFTP_ATTRIBUTES a;
    char *msg = NULL;

    *size = 0;
    *mtime = 0;
    memset(&a, 0, sizeof a);
    if (libssh2_sftp_stat(f->sftp, path, &a) == 0) {
        if ((a.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
            LIBSSH2_SFTP_S_ISDIR(a.permissions))
            return 0;
        *size = a.filesize;
        *mtime = (gint64)a.mtime;
        return 1;
    }
    if (libssh2_session_last_error(f->ssh, &msg, NULL, 0) ==
            LIBSSH2_ERROR_SFTP_PROTOCOL &&
        libssh2_sftp_last_error(f->sftp) == 2)      /* no such file */
        return 0;
    return -1;
}

static gboolean sftp_ping(Session *s)
{
    Sftp *f = (Sftp *)s;
    LIBSSH2_SFTP_ATTRIBUTES a;
    if (libssh2_sftp_stat(f->sftp, s->home, &a) == 0)
        return TRUE;
    s->dead = TRUE;
    return FALSE;
}

static void sftp_close(Session *s)
{
    Sftp *f = (Sftp *)s;

    if (f->sftp && !s->dead)
        libssh2_sftp_shutdown(f->sftp);
    if (f->ssh) {
        if (!s->dead)
            libssh2_session_disconnect(f->ssh, "Bye");
        libssh2_session_free(f->ssh);
    }
    if (f->fd >= 0)
        close(f->fd);
    g_free(s->home);
    g_free(f);
}

static const SessionOps sftp_ops = {
    sftp_list, sftp_download, sftp_upload, sftp_make_dir, sftp_remove_file,
    sftp_remove_dir, sftp_stat, sftp_ping, sftp_close
};

Session *sftp_open_session(const ConnInfo *info, LogFn log,
                           const SessionCallbacks *cb, char **err)
{
    Sftp *f = g_new0(Sftp, 1);
    SshConfig cfg;
    const char *user;
    char target[4096];
    int n;

    memset(&cfg, 0, sizeof cfg);
    ssh_config_read(&cfg, info->host);
    /* Same precedence as ssh: explicit, then config, then the local user. */
    user = info->user && *info->user ? info->user
         : cfg.user ? cfg.user : g_get_user_name();

    f->base.ops = &sftp_ops;
    f->base.log = log;
    f->base.log_ud = cb->ud;
    f->fd = net_connect(info->host, info->port, err);
    if (f->fd < 0)
        goto fail;

    f->ssh = libssh2_session_init();
    if (!f->ssh) {
        *err = g_strdup("libssh2_session_init failed");
        goto fail;
    }
    libssh2_session_set_blocking(f->ssh, 1);
    libssh2_session_set_timeout(f->ssh, NET_TIMEOUT_SECS * 1000L);
    if (libssh2_session_handshake(f->ssh, f->fd) != 0) {
        *err = ssh_error(f, "SSH handshake");
        goto fail;
    }
    if (!verify_host(f, info, cb->hostkey, cb->ud, err) ||
        !authenticate(f, info, user, &cfg, cb, err))
        goto fail;
    session_logf(&f->base, "Authenticated as %s", user);

    f->sftp = libssh2_sftp_init(f->ssh);
    if (!f->sftp) {
        *err = ssh_error(f, "Starting SFTP");
        goto fail;
    }
    n = libssh2_sftp_realpath(f->sftp, ".", target, sizeof target - 1);
    if (n > 0) {
        target[n] = 0;
        f->base.home = g_strdup(target);
    } else {
        f->base.home = g_strdup("/");
    }
    ssh_config_clear(&cfg);
    return &f->base;

fail:
    ssh_config_clear(&cfg);
    f->base.dead = TRUE;
    sftp_close(&f->base);
    return NULL;
}
