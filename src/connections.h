/* connections.h - saved connections. Passwords are never stored. */
#ifndef KETCH_CONNECTIONS_H
#define KETCH_CONNECTIONS_H

#include "proto.h"
#include <gtk/gtk.h>

typedef struct {
    char *name, *host, *user;
    char *key;                /* SSH key path; empty means search as ssh does */
    Protocol proto;
    int port;
} Saved;

void saved_free(gpointer p);

/* Shows the manager. current holds the top bar's values, to start a new host
 * from. Returns the connection to use (free with saved_free), or NULL. */
Saved *connections_dialog(GtkWindow *parent, const Saved *current);

#endif
