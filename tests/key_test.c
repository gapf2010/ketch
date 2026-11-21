/* Tries one login. usage: key_test PORT USER PASSWORD [PASSPHRASE...]
 * Each passphrase prompt consumes one PASSPHRASE; running out means the user
 * cancelled. KEY names a saved key, PWS is a comma-separated list of answers to
 * password prompts, and FTP=1 uses FTP.
 * Prints: RESULT <ok|fail> prompts=<n> retries=<n> pwasks=<n> <detail> */
#include "../src/proto.h"
#include <libssh2.h>
#include <stdio.h>
#include <stdlib.h>
static char **answers, **pws; static int left, prompts, retries, pwasks, pwi;
static void logline(const char *m, void *u) { (void)u; if (getenv("V")) puts(m); }
static gboolean yes(const char *h, int p, const char *f, void *u) { (void)h;(void)p;(void)f;(void)u; return TRUE; }
static char *ask(const char *path, gboolean retry, void *u) { (void)path;(void)u; prompts++; retries += retry;
    if (!left)
        return NULL;
    left--;
    return g_strdup(*answers++);
}
static char *askpw(const char *h, const char *user, gboolean retry, void *u) { (void)h;(void)user;(void)u; pwasks++; retries += retry;
    return pws && pws[pwi] ? g_strdup(pws[pwi++]) : NULL; }
int main(int c, char **v) {
    ConnInfo ci = { getenv("FTP") ? PROTO_FTP : PROTO_SFTP, "127.0.0.1", atoi(v[1]), v[2], v[3], getenv("KEY") }; char *err = NULL;
    SessionCallbacks cb = { yes, ask, askpw, NULL };
    answers = v + 4; left = c - 4; libssh2_init(0);
    if (getenv("PWS")) pws = g_strsplit(getenv("PWS"), ",", -1);
    Session *s = session_open(&ci, logline, &cb, &err);
    if (s && !s->ops->list(s, "/", &err)) { s->ops->close(s); s = NULL; }
    printf("RESULT %s prompts=%d retries=%d pwasks=%d %s\n", s ? "ok" : "fail", prompts, retries, pwasks, err ? err : "");
    if (s) s->ops->close(s);
    return 0; }
