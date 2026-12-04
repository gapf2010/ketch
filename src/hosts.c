/* hosts.c - saved hosts, shared by ketch and ketch-tui.
 *
 * Entries live in ~/.config/ketch/connections.ini. Each sits in a numbered group
 * with its name as a value, so any name is valid. No password or passphrase is
 * ever written: Ketch asks for them when the login turns out to need them.
 */
#include "hosts.h"

#include <glib/gstdio.h>
#include <stdlib.h>
#include <string.h>

void saved_free(gpointer p)
{
    Saved *s = p;
    if (s) {
        g_free(s->name);
        g_free(s->host);
        g_free(s->user);
        g_free(s->key);
        g_free(s);
    }
}

Saved *saved_copy(const Saved *o, const char *name)
{
    Saved *s = g_new0(Saved, 1);
    s->name = g_strdup(name ? name : o->name);
    s->host = g_strdup(o->host);
    s->user = g_strdup(o->user);
    s->key = g_strdup(o->key);
    s->proto = o->proto;
    s->port = o->port;
    return s;
}

gint saved_cmp(gconstpointer pa, gconstpointer pb)
{
    const Saved *a = *(Saved *const *)pa, *b = *(Saved *const *)pb;
    return g_utf8_collate(a->name, b->name);
}

static char *file_path(void)
{
    return g_build_filename(g_get_user_config_dir(), "ketch", "connections.ini",
                            NULL);
}

GPtrArray *hosts_load(void)
{
    GPtrArray *list = g_ptr_array_new_with_free_func(saved_free);
    GKeyFile *kf = g_key_file_new();
    char *path = file_path();

    if (g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
        char **groups = g_key_file_get_groups(kf, NULL);

        for (char **g = groups; *g; g++) {
            char *name = g_key_file_get_string(kf, *g, "name", NULL);
            char *host = g_key_file_get_string(kf, *g, "host", NULL);
            char *user = g_key_file_get_string(kf, *g, "user", NULL);
            char *proto = g_key_file_get_string(kf, *g, "protocol", NULL);
            char *key = g_key_file_get_string(kf, *g, "key", NULL);
            int port = g_key_file_get_integer(kf, *g, "port", NULL);

            /* A damaged entry is skipped rather than guessed at. */
            if (name && *name && host && *host && port >= 1 && port <= 65535) {
                Saved *s = g_new0(Saved, 1);
                s->name = g_strdup(name);
                s->host = g_strdup(host);
                s->user = g_strdup(user ? user : "");
                s->key = g_strdup(key ? key : "");
                s->proto = !g_strcmp0(proto, "ftp") ? PROTO_FTP : PROTO_SFTP;
                s->port = port;
                g_ptr_array_add(list, s);
            }
            g_free(name);
            g_free(host);
            g_free(user);
            g_free(proto);
            g_free(key);
        }
        g_strfreev(groups);
    }
    g_free(path);
    g_key_file_free(kf);
    g_ptr_array_sort(list, saved_cmp);
    return list;
}

gboolean hosts_save(GPtrArray *list, char **err)
{
    GKeyFile *kf = g_key_file_new();
    char *path = file_path();
    char *dir = g_path_get_dirname(path);
    GError *e = NULL;
    gboolean ok;

    for (guint i = 0; i < list->len; i++) {
        Saved *s = list->pdata[i];
        char group[32];

        g_snprintf(group, sizeof group, "connection%u", i + 1);
        g_key_file_set_string(kf, group, "name", s->name);
        g_key_file_set_string(kf, group, "protocol",
                              s->proto == PROTO_FTP ? "ftp" : "sftp");
        g_key_file_set_string(kf, group, "host", s->host);
        g_key_file_set_integer(kf, group, "port", s->port);
        g_key_file_set_string(kf, group, "user", s->user);
        g_key_file_set_string(kf, group, "key", s->key);
    }
    g_mkdir_with_parents(dir, 0700);
    ok = g_key_file_save_to_file(kf, path, &e);
    if (ok)
        g_chmod(path, 0600);    /* server and user names are nobody's business */
    else {
        *err = g_strdup(e->message);
        g_error_free(e);
    }
    g_free(dir);
    g_free(path);
    g_key_file_free(kf);
    return ok;
}

/* The path to store, or NULL with *problem set. Choosing the .pub file next to
 * a private key is an easy slip, so it is corrected rather than refused. */
static char *clean_key_path(const char *text, const char **problem)
{
    char *path = g_strstrip(g_strdup(text));

    if (!*path)
        return path;
    if (g_str_has_prefix(path, "~/")) {
        char *full = g_build_filename(g_get_home_dir(), path + 2, NULL);
        g_free(path);
        path = full;
    }
    if (g_str_has_suffix(path, ".pub")) {
        char *priv = g_strndup(path, strlen(path) - 4);
        if (g_file_test(priv, G_FILE_TEST_IS_REGULAR)) {
            g_free(path);
            path = priv;
        } else {
            g_free(priv);
        }
    }
    if (!g_path_is_absolute(path) ||
        !g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
        *problem = "That SSH key file doesn't exist.";
        g_free(path);
        return NULL;
    }
    return path;
}

Saved *hosts_check(const char *name_text, Protocol proto, const char *host_text,
                   const char *port_text, const char *user_text,
                   const char *key_text, GPtrArray *list, int editing,
                   const char **problem)
{
    char *name = g_strstrip(g_strdup(name_text));
    char *host = g_strstrip(g_strdup(host_text));
    char *user = g_strstrip(g_strdup(user_text));
    int port = atoi(port_text);
    char *key = NULL;
    Saved *s = NULL;

    if (!*name)
        *problem = "Give this host a name.";
    else if (!*host || strpbrk(host, "/ \t"))
        *problem = "Enter a hostname or IP address, without ftp:// or sftp://.";
    else if (port < 1 || port > 65535)
        *problem = "The port must be between 1 and 65535.";
    else
        key = proto == PROTO_SFTP ? clean_key_path(key_text, problem)
                                  : g_strdup("");

    for (guint i = 0; key && list && i < list->len; i++) {
        if ((int)i != editing && !strcmp(((Saved *)list->pdata[i])->name, name)) {
            *problem = "Another saved host already has that name.";
            g_clear_pointer(&key, g_free);
        }
    }
    if (key) {
        s = g_new0(Saved, 1);
        s->name = name;
        s->host = host;
        s->user = user;
        s->key = key;
        s->proto = proto;
        s->port = port;
        return s;
    }
    g_free(name);
    g_free(host);
    g_free(user);
    return NULL;
}
