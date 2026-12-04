/* Exercises the FTP/SFTP backends without any GUI.
 * usage: proto_test ftp|sftp PORT SERVER_ROOT WORK_DIR */
#include "../src/proto.h"
#include <glib/gstdio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef HAVE_SFTP
#include <libssh2.h>
#endif
static int fails;
#define CHECK(c) do { if (c) printf("ok   %s\n", #c); else { printf("FAIL %s (line %d)\n", #c, __LINE__); fails++; } } while (0)
static void nolog(const char *m, void *u) { (void)u; if (getenv("V")) puts(m); }
static int asked;
static gboolean accept_key(const char *h, int p, const char *f, void *u) { (void)h;(void)p;(void)u; asked++; printf("key %s\n", f); return TRUE; }
static gboolean reject_key(const char *h, int p, const char *f, void *u) { (void)h;(void)p;(void)f;(void)u; return FALSE; }
static gboolean go(guint64 d, void *u) { *(guint64 *)u = d; return TRUE; }
static gboolean stop(guint64 d, void *u) { (void)u; return d < 200000; }
static gboolean same(const char *a, const char *b) {
    char *x, *y; gsize n, m; gboolean r = FALSE;
    if (g_file_get_contents(a, &x, &n, NULL)) { if (g_file_get_contents(b, &y, &m, NULL)) { r = n == m && !memcmp(x, y, n); g_free(y);} g_free(x);} return r; }
int main(int c, char **v) {
    Protocol pr = !strcmp(v[1], "sftp") ? PROTO_SFTP : PROTO_FTP; int port = atoi(v[2]); const char *root = v[3], *work = v[4];
    SessionCallbacks no = { reject_key, NULL, NULL, NULL }, yes = { accept_key, NULL, NULL, NULL };
    ConnInfo ci = { pr, "127.0.0.1", port, "test", "wrong", NULL }; char *err = NULL, big[512], out[512], b2[512]; guint64 done = 0; (void)c;
#ifdef HAVE_SFTP
    libssh2_init(0);
#endif
    Session *s = session_open(&ci, nolog, &no, &err);
    CHECK(s == NULL); printf("  -> %s\n", err); g_clear_pointer(&err, g_free);
    if (pr == PROTO_SFTP) { CHECK(asked == 0); ci.pass = "secret"; s = session_open(&ci, nolog, &yes, &err); CHECK(s != NULL && asked == 1); if (s) s->ops->close(s); g_clear_pointer(&err, g_free); asked = 0; }
    ci.pass = "wrong"; s = session_open(&ci, nolog, &yes, &err); CHECK(s == NULL && err); printf("  -> %s\n", err); g_clear_pointer(&err, g_free);
    ci.pass = "secret"; s = session_open(&ci, nolog, &yes, &err);
    if (!s) { printf("FAIL connect: %s\n", err); return 1; }
    CHECK(asked == 0); CHECK(!strcmp(s->home, "/"));
    GPtrArray *l = s->ops->list(s, "/", &err); CHECK(l != NULL);
    gboolean spaced = FALSE, dir = FALSE, linkdir = FALSE, evil = FALSE, big_seen = FALSE;
    for (guint i = 0; l && i < l->len; i++) { Entry *e = l->pdata[i];
        if (!strcmp(e->name, "name with  spaces.txt")) spaced = e->size == 5 && e->mtime > 1000000;
        if (!strcmp(e->name, "sub")) dir = e->is_dir;
        if (!strcmp(e->name, "linkdir")) linkdir = e->is_dir && e->is_link;
        if (strstr(e->name, "evil")) evil = TRUE;
        if (!strcmp(e->name, "big.bin")) big_seen = e->size == 20000000; }
    CHECK(spaced); CHECK(dir); CHECK(linkdir); CHECK(!evil); CHECK(big_seen); if (l) g_ptr_array_unref(l);
    l = s->ops->list(s, "/nope", &err); CHECK(!l && err); printf("  -> %s\n", err); g_clear_pointer(&err, g_free); CHECK(!s->dead);
    g_snprintf(big, sizeof big, "%s/big.bin", root); g_snprintf(out, sizeof out, "%s/down.bin", work);
    CHECK(s->ops->download(s, "/big.bin", out, go, &done, &err)); CHECK(done == 20000000); CHECK(same(big, out));
    s->ops->make_dir(s, "/up"); s->ops->make_dir(s, "/up");  /* second is harmless */
    done = 0; CHECK(s->ops->upload(s, out, "/up/copy of big.bin", go, &done, &err));
    g_snprintf(b2, sizeof b2, "%s/up/copy of big.bin", root); CHECK(same(big, b2));
    g_clear_pointer(&err, g_free);
    CHECK(!s->ops->download(s, "/missing", out, go, &done, &err)); CHECK(err != NULL); printf("  -> %s\n", err); g_clear_pointer(&err, g_free);
    CHECK(!s->ops->upload(s, "/nonexistent/x", "/x", go, &done, &err)); g_clear_pointer(&err, g_free);
    char p1[512];
    CHECK(s->ops->ping(s));
    CHECK(!s->ops->download(s, "/big.bin", out, stop, NULL, &err)); CHECK(err && !strcmp(err, "Cancelled")); g_clear_pointer(&err, g_free);
    if (s->dead) { s->ops->close(s); s = session_open(&ci, nolog, &yes, &err); CHECK(s != NULL); }
    CHECK(s->ops->download(s, "/sub/inner.txt", out, go, &done, &err));
    /* checking for an existing file */
    { guint64 sz = 0; gint64 mt = 0; GStatBuf st;
      g_snprintf(p1, sizeof p1, "%s/big.bin", root); g_stat(p1, &st);
      CHECK(s->ops->stat(s, "/big.bin", &sz, &mt) == 1); CHECK(sz == 20000000); /* a listing may give only the date */
      CHECK(mt / 60 == (gint64)st.st_mtime / 60 || llabs(mt - (gint64)st.st_mtime) < 86400);
      CHECK(s->ops->stat(s, "/name with  spaces.txt", &sz, &mt) == 1 && sz == 5);
      CHECK(s->ops->stat(s, "/missing.txt", &sz, &mt) == 0);
      CHECK(s->ops->stat(s, "/nodir/missing.txt", &sz, &mt) == 0);
      CHECK(s->ops->stat(s, "/sub", &sz, &mt) == 0); CHECK(!s->dead);
      CHECK(s->ops->stat(s, "/sub/inner.txt", &sz, &mt) == 1 && sz == 3); }
    /* deleting */
    CHECK(s->ops->remove_file(s, "/up/copy of big.bin", &err)); g_snprintf(p1, sizeof p1, "%s/up/copy of big.bin", root); CHECK(!g_file_test(p1, G_FILE_TEST_EXISTS));
    CHECK(s->ops->remove_dir(s, "/up", &err)); g_snprintf(p1, sizeof p1, "%s/up", root); CHECK(!g_file_test(p1, G_FILE_TEST_EXISTS));
    CHECK(!s->ops->remove_file(s, "/missing", &err)); CHECK(err != NULL); g_clear_pointer(&err, g_free); CHECK(!s->dead);
    CHECK(!s->ops->remove_dir(s, "/sub", &err)); CHECK(err != NULL); printf("  -> %s\n", err); g_clear_pointer(&err, g_free); CHECK(!s->dead);
    CHECK(s->ops->remove_file(s, "/linkdir", &err)); g_snprintf(p1, sizeof p1, "%s/sub/inner.txt", root); CHECK(g_file_test(p1, G_FILE_TEST_EXISTS));
    g_snprintf(p1, sizeof p1, "%s/linkdir", root); CHECK(!g_file_test(p1, G_FILE_TEST_IS_SYMLINK));
    s->ops->close(s);
    printf(fails ? "\n%d FAILED\n" : "\nALL PASSED\n", fails); return fails != 0; }
