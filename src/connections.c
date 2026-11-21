/* connections.c - the connection manager.
 *
 * Entries live in ~/.config/ketch/connections.ini. Each sits in a numbered group
 * with its name as a value, so any name is valid. No password or passphrase is
 * ever written: Ketch asks for them when the login turns out to need them.
 */
#include "connections.h"

#include <glib/gstdio.h>
#include <stdlib.h>
#include <string.h>

enum { RESP_NEW = 1, RESP_EDIT, RESP_DELETE, RESP_CONNECT };
enum { C_NAME, C_ADDRESS, C_INDEX, C_N };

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

static Saved *saved_copy(const Saved *o, const char *name)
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

static gint saved_cmp(gconstpointer pa, gconstpointer pb)
{
    const Saved *a = *(Saved *const *)pa, *b = *(Saved *const *)pb;
    return g_utf8_collate(a->name, b->name);
}

static char *file_path(void)
{
    return g_build_filename(g_get_user_config_dir(), "ketch", "connections.ini",
                            NULL);
}

static GPtrArray *load_all(void)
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

static gboolean save_all(GPtrArray *list, char **err)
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

static void fill_store(GtkListStore *store, GPtrArray *list)
{
    gtk_list_store_clear(store);
    for (guint i = 0; i < list->len; i++) {
        Saved *s = list->pdata[i];
        GtkTreeIter it;
        char *addr = g_strdup_printf("%s://%s%s%s:%d",
                                     s->proto == PROTO_FTP ? "ftp" : "sftp",
                                     s->user, *s->user ? "@" : "", s->host,
                                     s->port);
        gtk_list_store_insert_with_values(store, &it, -1, C_NAME, s->name,
                                          C_ADDRESS, addr, C_INDEX, (int)i, -1);
        g_free(addr);
    }
}

static void show_message(GtkWidget *parent, const char *title, const char *text)
{
    GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(parent), GTK_DIALOG_MODAL,
        GTK_MESSAGE_WARNING, GTK_BUTTONS_OK, "%s", title);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "%s", text);
    gtk_dialog_run(GTK_DIALOG(d));
    gtk_widget_destroy(d);
}

typedef struct {
    GtkWidget *name, *proto, *host, *port, *user, *key, *browse, *key_label;
} Form;

static void on_form_proto(GtkComboBox *combo, gpointer ud)
{
    Form *f = ud;
    gboolean sftp = gtk_combo_box_get_active(combo) == 1;
    const char *port = gtk_entry_get_text(GTK_ENTRY(f->port));

    if (!port[0] || !strcmp(port, "21") || !strcmp(port, "22"))
        gtk_entry_set_text(GTK_ENTRY(f->port), sftp ? "22" : "21");
    gtk_widget_set_sensitive(f->key, sftp);
    gtk_widget_set_sensitive(f->browse, sftp);
    gtk_widget_set_sensitive(f->key_label, sftp);
}

static void on_browse(GtkButton *b, gpointer ud)
{
    Form *f = ud;
    GtkWidget *d = gtk_file_chooser_dialog_new("Choose SSH private key",
        GTK_WINDOW(gtk_widget_get_toplevel(GTK_WIDGET(b))),
        GTK_FILE_CHOOSER_ACTION_OPEN, "_Cancel", GTK_RESPONSE_CANCEL,
        "_Open", GTK_RESPONSE_OK, NULL);
    char *dir = g_build_filename(g_get_home_dir(), ".ssh", NULL);

    gtk_file_chooser_set_show_hidden(GTK_FILE_CHOOSER(d), TRUE);
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(d), dir);
    g_free(dir);
    if (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_OK) {
        char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(d));
        if (path)
            gtk_entry_set_text(GTK_ENTRY(f->key), path);
        g_free(path);
    }
    gtk_widget_destroy(d);
}

static void form_row(GtkWidget *grid, int row, GtkWidget *label, GtkWidget *field)
{
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    gtk_widget_set_hexpand(field, TRUE);
    gtk_grid_attach(GTK_GRID(grid), label, 0, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), field, 1, row, 1, 1);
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

/* Reads the form into a new Saved, or returns NULL with *problem set. */
static Saved *form_read(Form *f, GPtrArray *list, int editing,
                        const char **problem)
{
    Protocol proto = gtk_combo_box_get_active(GTK_COMBO_BOX(f->proto)) == 1
                         ? PROTO_SFTP : PROTO_FTP;
    char *name = g_strstrip(g_strdup(gtk_entry_get_text(GTK_ENTRY(f->name))));
    char *host = g_strstrip(g_strdup(gtk_entry_get_text(GTK_ENTRY(f->host))));
    char *user = g_strstrip(g_strdup(gtk_entry_get_text(GTK_ENTRY(f->user))));
    int port = atoi(gtk_entry_get_text(GTK_ENTRY(f->port)));
    char *key = NULL;
    Saved *s = NULL;

    if (!*name)
        *problem = "Give this host a name.";
    else if (!*host || strpbrk(host, "/ \t"))
        *problem = "Enter a hostname or IP address, without ftp:// or sftp://.";
    else if (port < 1 || port > 65535)
        *problem = "The port must be between 1 and 65535.";
    else
        key = proto == PROTO_SFTP
                  ? clean_key_path(gtk_entry_get_text(GTK_ENTRY(f->key)), problem)
                  : g_strdup("");

    for (guint i = 0; key && i < list->len; i++) {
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

/* Adds a host (editing < 0) or changes entry number editing. */
static void edit_host(GtkWidget *parent, const Saved *init, int editing,
                      GPtrArray *list)
{
    GtkWidget *d = gtk_dialog_new_with_buttons(
        editing < 0 ? "New host" : "Edit host", GTK_WINDOW(parent),
        GTK_DIALOG_MODAL, "_Cancel", GTK_RESPONSE_CANCEL, "_Save",
        GTK_RESPONSE_OK, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(d));
    GtkWidget *grid = gtk_grid_new();
    GtkWidget *keyrow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *note = gtk_label_new("Passwords and passphrases are never saved. "
                                    "Ketch asks when\nthe login needs one.");
    char port[16];
    Form f;

    f.name = gtk_entry_new();
    f.proto = gtk_combo_box_text_new();
    f.host = gtk_entry_new();
    f.port = gtk_entry_new();
    f.user = gtk_entry_new();
    f.key = gtk_entry_new();
    f.browse = gtk_button_new_with_label("Browse...");
    f.key_label = gtk_label_new("SSH key");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(f.proto), "FTP");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(f.proto), "SFTP");
    gtk_entry_set_placeholder_text(GTK_ENTRY(f.key),
                                   "Automatic: ssh-agent and ~/.ssh");
    gtk_entry_set_placeholder_text(GTK_ENTRY(f.user), "Optional");
    gtk_entry_set_width_chars(GTK_ENTRY(f.key), 34);
    gtk_box_pack_start(GTK_BOX(keyrow), f.key, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(keyrow), f.browse, FALSE, FALSE, 0);

    gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
    form_row(grid, 0, gtk_label_new("Name"), f.name);
    form_row(grid, 1, gtk_label_new("Protocol"), f.proto);
    form_row(grid, 2, gtk_label_new("Host or IP"), f.host);
    form_row(grid, 3, gtk_label_new("Port"), f.port);
    form_row(grid, 4, gtk_label_new("Username"), f.user);
    form_row(grid, 5, f.key_label, keyrow);

    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_box_set_spacing(GTK_BOX(box), 10);
    gtk_box_pack_start(GTK_BOX(box), grid, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), note, FALSE, FALSE, 0);

    gtk_entry_set_text(GTK_ENTRY(f.name), editing < 0 ? init->host : init->name);
    gtk_entry_set_text(GTK_ENTRY(f.host), init->host);
    gtk_entry_set_text(GTK_ENTRY(f.user), init->user);
    gtk_entry_set_text(GTK_ENTRY(f.key), init->key);
    g_snprintf(port, sizeof port, "%d", init->port);
    gtk_entry_set_text(GTK_ENTRY(f.port), port);
    g_signal_connect(f.proto, "changed", G_CALLBACK(on_form_proto), &f);
    g_signal_connect(f.browse, "clicked", G_CALLBACK(on_browse), &f);
    gtk_combo_box_set_active(GTK_COMBO_BOX(f.proto),
                             init->proto == PROTO_SFTP ? 1 : 0);
    gtk_entry_set_activates_default(GTK_ENTRY(f.name), TRUE);
    gtk_entry_set_activates_default(GTK_ENTRY(f.host), TRUE);
    gtk_entry_set_activates_default(GTK_ENTRY(f.port), TRUE);
    gtk_entry_set_activates_default(GTK_ENTRY(f.user), TRUE);
    gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_OK);
    gtk_widget_show_all(d);

    while (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_OK) {
        const char *problem = NULL;
        Saved *s = form_read(&f, list, editing, &problem);
        char *err = NULL;

        if (!s) {
            show_message(d, "This host can't be saved yet", problem);
            continue;
        }
        if (editing >= 0)
            g_ptr_array_remove_index(list, (guint)editing);
        g_ptr_array_add(list, s);
        g_ptr_array_sort(list, saved_cmp);
        if (!save_all(list, &err)) {
            show_message(d, "Could not save connections", err);
            g_free(err);
        }
        break;
    }
    gtk_widget_destroy(d);
}

static int selected_index(GtkWidget *view)
{
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(view));
    GtkTreeModel *model;
    GtkTreeIter it;
    int index = -1;

    if (gtk_tree_selection_get_selected(sel, &model, &it))
        gtk_tree_model_get(model, &it, C_INDEX, &index, -1);
    return index;
}

static void on_selection(GtkTreeSelection *sel, gpointer ud)
{
    gboolean any = gtk_tree_selection_get_selected(sel, NULL, NULL);
    gtk_dialog_set_response_sensitive(GTK_DIALOG(ud), RESP_CONNECT, any);
    gtk_dialog_set_response_sensitive(GTK_DIALOG(ud), RESP_DELETE, any);
    gtk_dialog_set_response_sensitive(GTK_DIALOG(ud), RESP_EDIT, any);
}

static void on_row(GtkTreeView *v, GtkTreePath *p, GtkTreeViewColumn *c,
                   gpointer ud)
{
    (void)v; (void)p; (void)c;
    gtk_dialog_response(GTK_DIALOG(ud), RESP_CONNECT);
}

Saved *connections_dialog(GtkWindow *parent, const Saved *current)
{
    GtkWidget *d = gtk_dialog_new_with_buttons("Connections", parent,
        GTK_DIALOG_MODAL, "_Delete", RESP_DELETE, "_New...", RESP_NEW,
        "_Edit...", RESP_EDIT, "C_lose", GTK_RESPONSE_CLOSE, "_Connect",
        RESP_CONNECT, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(d));
    GtkListStore *store = gtk_list_store_new(C_N, G_TYPE_STRING, G_TYPE_STRING,
                                             G_TYPE_INT);
    GtkWidget *view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(store));
    GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(view));
    GPtrArray *list = load_all();
    Saved *chosen = NULL;
    gboolean done = FALSE;

    gtk_window_set_default_size(GTK_WINDOW(d), 640, 340);
    gtk_container_set_border_width(GTK_CONTAINER(box), 8);
    gtk_tree_view_append_column(GTK_TREE_VIEW(view),
        gtk_tree_view_column_new_with_attributes("Name",
            gtk_cell_renderer_text_new(), "text", C_NAME, NULL));
    gtk_tree_view_append_column(GTK_TREE_VIEW(view),
        gtk_tree_view_column_new_with_attributes("Address",
            gtk_cell_renderer_text_new(), "text", C_ADDRESS, NULL));
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(sw), GTK_SHADOW_IN);
    gtk_container_add(GTK_CONTAINER(sw), view);
    gtk_box_pack_start(GTK_BOX(box), sw, TRUE, TRUE, 0);
    g_signal_connect(sel, "changed", G_CALLBACK(on_selection), d);
    g_signal_connect(view, "row-activated", G_CALLBACK(on_row), d);
    fill_store(store, list);
    on_selection(sel, d);
    gtk_widget_show_all(d);

    while (!done) {
        int resp = gtk_dialog_run(GTK_DIALOG(d));
        int index = selected_index(view);
        char *err = NULL;

        if (resp == RESP_NEW) {
            edit_host(d, current, -1, list);
            fill_store(store, list);
        } else if (resp == RESP_EDIT && index >= 0) {
            edit_host(d, list->pdata[index], index, list);
            fill_store(store, list);
        } else if (resp == RESP_DELETE && index >= 0) {
            g_ptr_array_remove_index(list, (guint)index);
            if (!save_all(list, &err)) {
                show_message(d, "Could not save connections", err);
                g_free(err);
            }
            fill_store(store, list);
        } else if (resp == RESP_CONNECT && index >= 0) {
            chosen = saved_copy(list->pdata[index], NULL);
            done = TRUE;
        } else if (resp != RESP_DELETE && resp != RESP_CONNECT &&
                   resp != RESP_EDIT) {
            done = TRUE;
        }
    }
    gtk_widget_destroy(d);
    g_ptr_array_unref(list);
    g_object_unref(store);
    return chosen;
}
