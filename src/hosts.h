/* hosts.h - saved hosts. Passwords and passphrases are never stored. */
#ifndef KETCH_HOSTS_H
#define KETCH_HOSTS_H

#include "proto.h"

typedef struct {
    char *name, *host, *user;
    char *key;                /* SSH key path; empty means search as ssh does */
    Protocol proto;
    int port;
} Saved;

void saved_free(gpointer p);
Saved *saved_copy(const Saved *o, const char *name);  /* name NULL: same */
gint saved_cmp(gconstpointer a, gconstpointer b);     /* by name */

GPtrArray *hosts_load(void);                          /* sorted by name */
gboolean hosts_save(GPtrArray *list, char **err);

/* Checks a host as typed into a form and returns it cleaned up, or NULL with
 * *problem set to a message for the user. editing is the index in list of the
 * entry being changed, or -1 for a new one; names must be unique. A key path
 * may start with ~/, and a .pub path becomes its private key. */
Saved *hosts_check(const char *name, Protocol proto, const char *host,
                   const char *port, const char *user, const char *key,
                   GPtrArray *list, int editing, const char **problem);

#endif
