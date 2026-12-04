/* connections.h - saved connections. Passwords are never stored. */
#ifndef KETCH_CONNECTIONS_H
#define KETCH_CONNECTIONS_H

#include "hosts.h"
#include <gtk/gtk.h>

/* Shows the manager. current holds the top bar's values, to start a new host
 * from. Returns the connection to use (free with saved_free), or NULL. */
Saved *connections_dialog(GtkWindow *parent, const Saved *current);

#endif
