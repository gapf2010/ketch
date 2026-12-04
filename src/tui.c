/* tui.c - ketch-tui: the terminal version of Ketch, using ncurses.
 *
 * Connections, transfers and deletes run in engine.c, exactly as in the GTK
 * version. This file draws the screen and turns keys into engine calls. It
 * runs a GLib main loop so that the engine's results arrive the same way;
 * keys are read when stdin becomes readable. Dialogs are modal: while one is
 * open, results from the workers wait in the main loop's queue.
 */
#define NCURSES_WIDECHAR 1

#include "engine.h"
#include "hosts.h"

#include <curses.h>
#include <errno.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <langinfo.h>
#include <locale.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#ifndef KETCH_VERSION
#define KETCH_VERSION "unknown"
#endif

#define MAX_LOG_LINES 500
#define MIN_COLS 50
#define MIN_LINES 16
#define KCTRL(c) ((c) & 0x1f)

enum { FOCUS_LOCAL, FOCUS_REMOTE, FOCUS_QUEUE };
enum { C_DIR = 1, C_MARK, C_BAR, C_KEY, C_ERR, C_DIM };

typedef struct {
    gboolean remote;
    char *cwd;
    GPtrArray *entries;       /* Entry*, the first one ".." except at / */
    int cur, top, height;
    GHashTable *marked;       /* names */
    char *want;               /* name to put the cursor on after a listing */
} Panel;

static struct {
    Panel local, remote;
    int focus;
    Conn *conn;
    gboolean connected;
    char *label;              /* "sftp://user@host:22" of the connection */
    char *last_target;        /* the server the queue was last working with */
    GPtrArray *queue;         /* every QItem, in the order shown */
    GQueue pending;
    QItem *active;
    gboolean paused;
    int qcur, qtop, qheight;
    gboolean dirty_local, dirty_remote;
    GPtrArray *log;
    GMainLoop *loop;
    gboolean utf8, colors;
    /* what the connect form showed last time */
    Protocol f_proto;
    char *f_host, *f_port, *f_user, *f_key;
} t;

/* Set by the signal handler; a byte on sig_pipe wakes the main loop. */
static volatile sig_atomic_t got_quit, got_winch;
static int sig_pipe[2] = { -1, -1 };

static void draw(void);
static void queue_pump(void);
static void remote_list(const char *path);
static void do_disconnect(void);

/* -- text in display columns ---------------------------------------- */

/* Display width of one character. Control characters become '?'. */
static int char_width(gunichar c)
{
    int w;

    if (c < 0x20 || (c >= 0x7f && c < 0xa0))
        return -1;
    w = wcwidth((wchar_t)c);
    return w < 0 ? -1 : w;
}

static int text_width(const char *s)
{
    int w = 0;

    for (const char *p = s; *p; p = g_utf8_next_char(p)) {
        int cw = char_width(g_utf8_get_char(p));
        w += cw < 0 ? 1 : cw;
    }
    return w;
}

/* Draws s in exactly width columns at (y, x): padded with spaces, or cut with
 * an ellipsis. right aligns it to the right edge. */
static void put(int y, int x, int width, const char *s, gboolean right)
{
    wchar_t buf[1024];
    int n = 0, used = 0, total;
    const char *p;

    if (width <= 0)
        return;
    if (!g_utf8_validate(s, -1, NULL))
        s = "?";
    total = text_width(s);
    if (right && total < width) {
        for (; used < width - total && n < 1000; used++)
            buf[n++] = L' ';
    }
    for (p = s; *p && n < 1000; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);
        int cw = char_width(c);

        if (cw < 0) {
            c = '?';
            cw = 1;
        }
        if (used + cw > width || (total > width && used + cw > width - 1)) {
            if (total > width && used < width) {
                buf[n++] = t.utf8 ? (wchar_t)0x2026 : L'~';
                used++;
            }
            break;
        }
        buf[n++] = (wchar_t)c;
        used += cw;
    }
    for (; used < width && n < 1023; used++)
        buf[n++] = L' ';
    buf[n] = 0;
    mvaddnwstr(y, x, buf, n);
}

/* Splits text into lines of at most width columns, at spaces where it can. */
static GPtrArray *wrap(const char *text, int width)
{
    GPtrArray *lines = g_ptr_array_new_with_free_func(g_free);
    char **paras = g_strsplit(text, "\n", -1);

    for (char **para = paras; *para; para++) {
        const char *p = *para;

        if (!*p)
            g_ptr_array_add(lines, g_strdup(""));
        while (*p) {
            const char *q = p, *brk = NULL;
            int w = 0;

            while (*q) {
                gunichar c = g_utf8_get_char(q);
                int cw = char_width(c);

                cw = cw < 0 ? 1 : cw;
                if (w + cw > width)
                    break;
                if (c == ' ')
                    brk = q;
                w += cw;
                q = g_utf8_next_char(q);
            }
            if (*q && brk && brk > p)
                q = brk;
            if (q == p)                 /* width too small for one char */
                q = g_utf8_next_char(p);
            g_ptr_array_add(lines, g_strndup(p, (gsize)(q - p)));
            p = q;
            while (*p == ' ')
                p++;
        }
    }
    g_strfreev(paras);
    return lines;
}

/* -- log ------------------------------------------------------------ */

static void log_line(const char *msg)
{
    char stamp[16];
    time_t now = time(NULL);
    struct tm tm;
    char *safe = g_utf8_make_valid(msg, -1);
    char **parts = g_strsplit(safe, "\n", -1);

    localtime_r(&now, &tm);
    strftime(stamp, sizeof stamp, "%H:%M:%S", &tm);
    for (char **p = parts; *p; p++)
        if (**p)
            g_ptr_array_add(t.log, g_strdup_printf("%s  %s", stamp, *p));
    while (t.log->len > MAX_LOG_LINES)
        g_ptr_array_remove_index(t.log, 0);
    g_strfreev(parts);
    g_free(safe);
}

/* -- terminal size -------------------------------------------------- */

/* Picks up a new terminal size. Returns TRUE if it changed. */
static gboolean check_resize(void)
{
    struct winsize ws;

    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row && ws.ws_col &&
        (ws.ws_row != LINES || ws.ws_col != COLS)) {
        resizeterm(ws.ws_row, ws.ws_col);
        clear();
        return TRUE;
    }
    return FALSE;
}

/* Reads a key inside a dialog. Returns the get_wch() result; a terminal
 * resize comes back as KEY_CODE_YES with *ch set to KEY_RESIZE. */
static int modal_key(wint_t *ch)
{
    int r;

    timeout(200);
    for (;;) {
        r = get_wch(ch);
        if (r != ERR)
            break;
        if (got_quit) {         /* Ctrl-C: cancel the dialog, then quit */
            *ch = 27;
            r = OK;
            break;
        }
        got_winch = 0;
        if (check_resize()) {
            *ch = KEY_RESIZE;
            r = KEY_CODE_YES;
            break;
        }
    }
    timeout(0);
    return r;
}

/* -- dialogs -------------------------------------------------------- */

/* Clears a centred box of h rows and w columns with a frame and title, and
 * gives back its top-left corner. */
static void frame(int h, int w, const char *title, int *y0, int *x0)
{
    if (w > COLS)
        w = COLS;
    if (h > LINES)
        h = LINES;
    *y0 = (LINES - h) / 2;
    *x0 = (COLS - w) / 2;
    for (int i = 0; i < h; i++)
        mvhline(*y0 + i, *x0, ' ', w);
    attron(A_BOLD);
    mvaddch(*y0, *x0, ACS_ULCORNER);
    mvhline(*y0, *x0 + 1, ACS_HLINE, w - 2);
    mvaddch(*y0, *x0 + w - 1, ACS_URCORNER);
    mvvline(*y0 + 1, *x0, ACS_VLINE, h - 2);
    mvvline(*y0 + 1, *x0 + w - 1, ACS_VLINE, h - 2);
    mvaddch(*y0 + h - 1, *x0, ACS_LLCORNER);
    mvhline(*y0 + h - 1, *x0 + 1, ACS_HLINE, w - 2);
    mvaddch(*y0 + h - 1, *x0 + w - 1, ACS_LRCORNER);
    if (title && *title) {
        char *tt = g_strdup_printf(" %s ", title);
        int tw = MIN(text_width(tt), w - 4);
        put(*y0, *x0 + (w - tw) / 2, tw, tt, FALSE);
        g_free(tt);
    }
    attroff(A_BOLD);
}

static int dialog_width(void)
{
    return MIN(COLS - 2, 72);
}

/* Shows text and waits for one of the keys in keys (lowercase letters), Enter
 * or Esc. Returns the letter, '\n' or 27. */
static int ask_keys(const char *title, const char *text, const char *hint,
                    const char *keys)
{
    for (;;) {
        int w = dialog_width(), y0, x0;
        GPtrArray *lines = wrap(text, w - 4);
        int h = MIN((int)lines->len + 4, LINES);
        wint_t ch;
        int r;

        draw();
        frame(h, w, title, &y0, &x0);
        for (guint i = 0; i < lines->len && (int)i < h - 4; i++)
            put(y0 + 1 + (int)i, x0 + 2, w - 4, lines->pdata[i], FALSE);
        attron(A_BOLD);
        put(y0 + h - 2, x0 + 2, w - 4, hint, TRUE);
        attroff(A_BOLD);
        g_ptr_array_unref(lines);
        curs_set(0);
        refresh();

        r = modal_key(&ch);
        if (r == KEY_CODE_YES)
            continue;
        if (ch == '\n' || ch == '\r' || ch == KEY_ENTER)
            return '\n';
        if (ch == 27)
            return 27;
        if (ch < 128 && strchr(keys, g_ascii_tolower((int)ch)))
            return g_ascii_tolower((int)ch);
    }
}

static void message_box(const char *title, const char *text)
{
    ask_keys(title, text, "Press Enter", "");
}

/* Yes or no. Enter gives dflt, Esc gives no. */
static gboolean confirm(const char *title, const char *text, gboolean dflt)
{
    int k = ask_keys(title, text, dflt ? "[Y]es / [n]o" : "[y]es / [N]o", "yn");
    return k == 'y' || (k == '\n' && dflt);
}

/* -- a one-line text editor ----------------------------------------- */

typedef struct {
    GArray *s;                /* gunichar */
    int cur, scroll;
    gboolean hidden;
} Edit;

static void edit_init(Edit *e, const char *text, gboolean hidden)
{
    e->s = g_array_new(FALSE, FALSE, sizeof(gunichar));
    e->hidden = hidden;
    for (const char *p = text ? text : ""; *p; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);
        g_array_append_val(e->s, c);
    }
    e->cur = (int)e->s->len;
    e->scroll = 0;
}

static void edit_set(Edit *e, const char *text)
{
    g_array_free(e->s, TRUE);
    edit_init(e, text, e->hidden);
}

static char *edit_text(const Edit *e)
{
    return g_ucs4_to_utf8((const gunichar *)(void *)e->s->data,
                          (glong)e->s->len, NULL, NULL, NULL);
}

static void edit_free(Edit *e)
{
    if (e->hidden && e->s->len)
        memset(e->s->data, 0, e->s->len * sizeof(gunichar));
    g_array_free(e->s, TRUE);
}

/* Returns TRUE if the key was an editing key. */
static gboolean edit_key(Edit *e, int r, wint_t ch)
{
    if (r == KEY_CODE_YES) {
        switch (ch) {
        case KEY_LEFT:      if (e->cur > 0) e->cur--; return TRUE;
        case KEY_RIGHT:     if (e->cur < (int)e->s->len) e->cur++; return TRUE;
        case KEY_HOME:      e->cur = 0; return TRUE;
        case KEY_END:       e->cur = (int)e->s->len; return TRUE;
        case KEY_DC:
            if (e->cur < (int)e->s->len)
                g_array_remove_index(e->s, (guint)e->cur);
            return TRUE;
        case KEY_BACKSPACE:
            if (e->cur > 0)
                g_array_remove_index(e->s, (guint)--e->cur);
            return TRUE;
        }
        return FALSE;
    }
    if (ch == 127 || ch == KCTRL('h')) {
        if (e->cur > 0)
            g_array_remove_index(e->s, (guint)--e->cur);
        return TRUE;
    }
    if (ch == KCTRL('a')) {
        e->cur = 0;
        return TRUE;
    }
    if (ch == KCTRL('e')) {
        e->cur = (int)e->s->len;
        return TRUE;
    }
    if (ch == KCTRL('u')) {
        g_array_set_size(e->s, 0);
        e->cur = 0;
        return TRUE;
    }
    if (ch >= 32 && ch != 127 && g_unichar_validate((gunichar)ch) &&
        char_width((gunichar)ch) >= 0) {
        gunichar c = (gunichar)ch;
        g_array_insert_val(e->s, (guint)e->cur, c);
        e->cur++;
        return TRUE;
    }
    return FALSE;
}

/* Draws the field; with focus, also places the terminal cursor in it. */
static void edit_draw(Edit *e, int y, int x, int width, gboolean focus)
{
    GString *out = g_string_new(NULL);
    int w = 0, curx = 0;

    if (e->cur < e->scroll)
        e->scroll = e->cur;
    /* scroll right until the cursor fits */
    for (;;) {
        int cw = 0;
        for (int i = e->scroll; i < e->cur; i++) {
            int c = e->hidden ? 1 : char_width(g_array_index(e->s, gunichar, i));
            cw += c < 0 ? 1 : c;
        }
        if (cw < width || e->scroll >= e->cur)
            break;
        e->scroll++;
    }
    for (int i = e->scroll; i < (int)e->s->len; i++) {
        gunichar c = e->hidden ? '*' : g_array_index(e->s, gunichar, i);
        int cw = char_width(c);

        if (cw < 0) {
            c = '?';
            cw = 1;
        }
        if (w + cw > width)
            break;
        if (i == e->cur)
            curx = w;
        g_string_append_unichar(out, c);
        w += cw;
    }
    if (e->cur >= (int)e->s->len)
        curx = w;
    attron(A_UNDERLINE);
    put(y, x, width, out->str, FALSE);
    attroff(A_UNDERLINE);
    g_string_free(out, TRUE);
    if (focus) {
        move(y, x + MIN(curx, width - 1));
        curs_set(1);
    }
}

/* Asks for one line of text. Returns it, or NULL on Esc. */
static char *input_box(const char *title, const char *text, const char *init,
                       gboolean hidden)
{
    Edit e;
    char *result = NULL;

    edit_init(&e, init, hidden);
    for (;;) {
        int w = dialog_width(), y0, x0;
        GPtrArray *lines = wrap(text, w - 4);
        int h = MIN((int)lines->len + 6, LINES);
        wint_t ch;
        int r;

        draw();
        curs_set(0);
        frame(h, w, title, &y0, &x0);
        for (guint i = 0; i < lines->len && (int)i < h - 6; i++)
            put(y0 + 1 + (int)i, x0 + 2, w - 4, lines->pdata[i], FALSE);
        attron(A_BOLD);
        put(y0 + h - 2, x0 + 2, w - 4, "Enter: OK   Esc: cancel", TRUE);
        attroff(A_BOLD);
        edit_draw(&e, y0 + h - 4, x0 + 2, w - 4, TRUE);
        g_ptr_array_unref(lines);
        refresh();

        r = modal_key(&ch);
        if (r == KEY_CODE_YES && ch == KEY_RESIZE)
            continue;
        if (r == OK && (ch == '\n' || ch == '\r')) {
            result = edit_text(&e);
            break;
        }
        if (r == KEY_CODE_YES && ch == KEY_ENTER) {
            result = edit_text(&e);
            break;
        }
        if (r == OK && ch == 27)
            break;
        edit_key(&e, r, ch);
    }
    curs_set(0);
    edit_free(&e);
    return result;
}

/* -- forms (connect and saved-host dialogs) ------------------------- */

typedef struct {
    const char *label;
    gboolean choice;          /* FTP / SFTP selector */
    Edit e;
    int value;                /* for a choice: 0 FTP, 1 SFTP */
    gboolean disabled;
} Field;

typedef struct {
    Field *f;
    int n, proto, port, key;  /* indices, or -1 */
} Form;

static void form_proto_changed(Form *fm)
{
    gboolean sftp = fm->f[fm->proto].value == 1;

    if (fm->port >= 0) {
        char *port = edit_text(&fm->f[fm->port].e);
        if (!*port || !strcmp(port, "21") || !strcmp(port, "22"))
            edit_set(&fm->f[fm->port].e, sftp ? "22" : "21");
        g_free(port);
    }
    if (fm->key >= 0)
        fm->f[fm->key].disabled = !sftp;
}

/* Runs the form until Enter (TRUE) or Esc (FALSE). Field values stay in fm,
 * so a caller can run it again after a validation message. */
static gboolean form_run(const char *title, const char *note, Form *fm)
{
    static int focus;
    int labelw = 0;

    focus = 0;
    for (int i = 0; i < fm->n; i++)
        labelw = MAX(labelw, text_width(fm->f[i].label));
    for (;;) {
        int w = dialog_width(), y0, x0;
        GPtrArray *lines = wrap(note ? note : "", w - 4);
        int h = MIN(fm->n * 2 + (int)lines->len + 4, LINES);
        int fx, fw;
        wint_t ch;
        int r;

        draw();
        curs_set(0);
        frame(h, w, title, &y0, &x0);
        fx = x0 + 3 + labelw + 2;
        fw = x0 + w - 3 - fx;
        for (int i = 0; i < fm->n; i++) {
            Field *f = &fm->f[i];
            int y = y0 + 1 + i * 2;

            if (f->disabled)
                attron(A_DIM);
            put(y, x0 + 2, labelw + 1, f->label, TRUE);
            if (f->choice) {
                char *v = g_strdup_printf("%s FTP   %s SFTP%s",
                                          f->value == 0 ? "(*)" : "( )",
                                          f->value == 1 ? "(*)" : "( )",
                                          i == focus ? "   (Space changes)" : "");
                if (i == focus)
                    attron(A_REVERSE);
                put(y, fx, fw, v, FALSE);
                attroff(A_REVERSE);
                g_free(v);
            } else if (f->disabled) {
                put(y, fx, fw, "(SFTP only)", FALSE);
            } else {
                edit_draw(&f->e, y, fx, fw, FALSE);
            }
            attroff(A_DIM);
        }
        for (guint i = 0; i < lines->len; i++)
            put(y0 + 1 + fm->n * 2 + (int)i, x0 + 2, w - 4, lines->pdata[i],
                FALSE);
        attron(A_BOLD);
        put(y0 + h - 2, x0 + 2, w - 4,
            "Tab/arrows: move   Enter: OK   Esc: cancel", TRUE);
        attroff(A_BOLD);
        if (!fm->f[focus].choice)
            edit_draw(&fm->f[focus].e, y0 + 1 + focus * 2, fx, fw, TRUE);
        g_ptr_array_unref(lines);
        refresh();

        r = modal_key(&ch);
        if (r == KEY_CODE_YES && ch == KEY_RESIZE)
            continue;
        if ((r == OK && (ch == '\n' || ch == '\r')) ||
            (r == KEY_CODE_YES && ch == KEY_ENTER)) {
            curs_set(0);
            return TRUE;
        }
        if (r == OK && ch == 27) {
            curs_set(0);
            return FALSE;
        }
        if ((r == OK && ch == '\t') ||
            (r == KEY_CODE_YES && ch == KEY_DOWN)) {
            do
                focus = (focus + 1) % fm->n;
            while (fm->f[focus].disabled);
            continue;
        }
        if (r == KEY_CODE_YES && (ch == KEY_UP || ch == KEY_BTAB)) {
            do
                focus = (focus + fm->n - 1) % fm->n;
            while (fm->f[focus].disabled);
            continue;
        }
        if (fm->f[focus].choice) {
            if ((r == OK && ch == ' ') ||
                (r == KEY_CODE_YES && (ch == KEY_LEFT || ch == KEY_RIGHT))) {
                fm->f[focus].value = !fm->f[focus].value;
                if (focus == fm->proto)
                    form_proto_changed(fm);
            }
            continue;
        }
        edit_key(&fm->f[focus].e, r, ch);
    }
}

static void form_free(Form *fm)
{
    for (int i = 0; i < fm->n; i++)
        if (!fm->f[i].choice)
            edit_free(&fm->f[i].e);
}

/* -- questions from the engine -------------------------------------- */

static gboolean ui_confirm_hostkey(const char *host, int port,
                                   const char *fingerprint)
{
    char *text = g_strdup_printf(
        "First connection to %s:%d.\n\nHost key fingerprint:\n%s\n\n"
        "Only continue if this matches the fingerprint your server "
        "administrator gave you.", host, port, fingerprint);
    gboolean ok = confirm("Trust this server?", text, FALSE);

    g_free(text);
    draw();
    return ok;
}

/* "15 KB, 2026-12-04 08:30" for the overwrite question */
static char *file_facts(guint64 size, gint64 mtime)
{
    char *sz = g_format_size(size), *out;
    char date[32] = "date unknown";
    time_t tt = (time_t)mtime;
    struct tm tm;

    if (mtime && localtime_r(&tt, &tm))
        strftime(date, sizeof date, "%Y-%m-%d %H:%M", &tm);
    out = g_strdup_printf("%s, %s", sz, date);
    g_free(sz);
    return out;
}

/* The facts the overwrite question shows. */
static char *overwrite_text(const QItem *q, guint64 old_size, gint64 old_mtime,
                            guint64 new_size, gint64 new_mtime)
{
    char *old = file_facts(old_size, old_mtime);
    char *new = file_facts(new_size, new_mtime);
    const char *cmp = !old_mtime || !new_mtime ? ""
                      : new_mtime > old_mtime  ? " (newer)"
                      : new_mtime < old_mtime  ? " (older)"
                                               : " (same date)";
    char *text = g_strdup_printf("%s\nalready exists %s.\n\n"
                                 "Existing:  %s\nCopying:   %s%s",
                                 q->upload ? q->remote : q->local,
                                 q->upload ? "on the server" : "on this computer",
                                 old, new, cmp);
    g_free(old);
    g_free(new);
    return text;
}

static Overwrite ui_ask_overwrite(const QItem *q, guint64 old_size,
                                  gint64 old_mtime, guint64 new_size,
                                  gint64 new_mtime)
{
    char *facts = overwrite_text(q, old_size, old_mtime, new_size, new_mtime);
    char *text = g_strdup_printf(
        "%s\n\n"
        "  o  overwrite this file          s  skip this file\n"
        "  a  overwrite all                k  skip all\n"
        "  n  overwrite all if newer: replace only older files\n\n"
        "The \"all\" choices apply to the rest of the queue.", facts);
    int k = ask_keys("Replace the existing file?", text, "Enter or Esc: skip",
                     "osakn");

    g_free(facts);
    g_free(text);
    draw();
    switch (k) {
    case 'o': return OW_OVERWRITE;
    case 'a': return OW_OVERWRITE_ALL;
    case 'k': return OW_SKIP_ALL;
    case 'n': return OW_NEWER_ALL;
    default:  return OW_SKIP;
    }
}

static char *ui_ask_secret(const char *title, const char *text)
{
    char *secret = input_box(title, text, "", TRUE);

    if (secret && !*secret) {
        g_free(secret);
        secret = NULL;
    }
    draw();
    return secret;
}

/* -- file panels ---------------------------------------------------- */

static Entry *panel_entry(Panel *p, int i)
{
    return p->entries && i >= 0 && i < (int)p->entries->len
               ? p->entries->pdata[i] : NULL;
}

/* Replaces a panel's listing, keeping the cursor on the same name if it is
 * still there (or on p->want, after going up a folder). */
static void panel_set(Panel *p, const char *path, GPtrArray *list)
{
    Entry *old = panel_entry(p, p->cur);
    char *keep = g_strdup(p->want ? p->want : old ? old->name : NULL);
    gboolean same = p->cwd && !strcmp(p->cwd, path);

    g_ptr_array_sort(list, entry_cmp);
    if (strcmp(path, "/"))
        g_ptr_array_insert(list, 0, entry_new("..", 0, 0, TRUE, FALSE));
    if (p->entries)
        g_ptr_array_unref(p->entries);
    p->entries = list;
    if (!same) {
        g_free(p->cwd);
        p->cwd = g_strdup(path);
        g_hash_table_remove_all(p->marked);
        p->top = 0;
    }
    p->cur = 0;
    for (guint i = 0; keep && i < list->len; i++) {
        if (!strcmp(((Entry *)list->pdata[i])->name, keep)) {
            p->cur = (int)i;
            break;
        }
    }
    g_clear_pointer(&p->want, g_free);
    g_free(keep);
}

static void panel_load_local(const char *path)
{
    GError *e = NULL;
    GDir *dir = g_dir_open(path, 0, &e);
    GPtrArray *list;
    const char *name;

    if (!dir) {
        log_line(e->message);
        g_error_free(e);
        return;
    }
    list = g_ptr_array_new_with_free_func(entry_free);
    while ((name = g_dir_read_name(dir))) {
        char *full = path_join(path, name);
        GStatBuf st, target;

        if (g_utf8_validate(name, -1, NULL) && g_lstat(full, &st) == 0) {
            gboolean is_link = S_ISLNK(st.st_mode);
            /* A link shows its target's details; a dangling one still shows,
             * so that it can be deleted. */
            if (is_link && g_stat(full, &target) == 0)
                st = target;
            g_ptr_array_add(list, entry_new(name, (guint64)st.st_size,
                                            st.st_mtime, S_ISDIR(st.st_mode),
                                            is_link));
        }
        g_free(full);
    }
    g_dir_close(dir);
    panel_set(&t.local, path, list);
}

static void remote_list(const char *path)
{
    if (t.conn)
        engine_list(t.conn, path);
}

static void panel_navigate(Panel *p, const char *path)
{
    if (p->remote)
        remote_list(path);
    else
        panel_load_local(path);
}

static void panel_up(Panel *p)
{
    char *up;

    if (!p->cwd || !strcmp(p->cwd, "/"))
        return;
    up = path_parent(p->cwd);
    g_free(p->want);
    p->want = g_path_get_basename(p->cwd);
    panel_navigate(p, up);
    g_free(up);
}

static void panel_refresh(Panel *p)
{
    if (p->cwd)
        panel_navigate(p, p->cwd);
}

/* The marked entries, or the one under the cursor when none is marked, as
 * Entries named by full path. Never "..". */
static GPtrArray *panel_selected(Panel *p)
{
    GPtrArray *out = g_ptr_array_new_with_free_func(entry_free);
    gboolean any = g_hash_table_size(p->marked) > 0;

    for (guint i = 0; p->entries && p->cwd && i < p->entries->len; i++) {
        Entry *e = p->entries->pdata[i];
        char *full;

        if (!strcmp(e->name, ".."))
            continue;
        if (any ? !g_hash_table_contains(p->marked, e->name)
                : (int)i != p->cur)
            continue;
        full = path_join(p->cwd, e->name);
        g_ptr_array_add(out, entry_new(full, e->size, e->mtime, e->is_dir,
                                       e->is_link));
        g_free(full);
    }
    return out;
}

static void panel_move(Panel *p, int delta)
{
    int n = p->entries ? (int)p->entries->len : 0;

    p->cur = CLAMP(p->cur + delta, 0, MAX(n - 1, 0));
}

/* -- the queue ------------------------------------------------------ */

static const char *state_text(const QItem *q)
{
    switch (q->state) {
    case ST_PENDING:   return "Pending";
    case ST_ACTIVE:    return q->upload ? "Uploading" : "Downloading";
    case ST_DONE:      return "Done";
    case ST_FAILED:    return "Failed";
    case ST_CANCELLED: return "Cancelled";
    case ST_SKIPPED:   return "Skipped";
    }
    return "";
}

static void item_free(QItem *q)
{
    g_free(q->local);
    g_free(q->remote);
    g_free(q);
}

static void item_remove(QItem *q)
{
    g_ptr_array_remove(t.queue, q);
    item_free(q);
    t.qcur = CLAMP(t.qcur, 0, MAX((int)t.queue->len - 1, 0));
}

static void queue_append(gboolean upload, const char *local, const char *remote,
                         guint64 size)
{
    QItem *q = g_new0(QItem, 1);

    q->upload = upload;
    q->local = g_strdup(local);
    q->remote = g_strdup(remote);
    q->size = size;
    q->state = ST_PENDING;
    g_ptr_array_add(t.queue, q);
    g_queue_push_tail(&t.pending, q);
}

static void queue_pump(void)
{
    QItem *q;

    if (t.active || !t.connected || !t.conn || t.paused)
        return;
    q = g_queue_pop_head(&t.pending);
    if (!q) {
        engine_reset_overwrite();   /* the next batch asks again */
        if (t.dirty_local) {
            panel_load_local(t.local.cwd);
            t.dirty_local = FALSE;
        }
        if (t.dirty_remote) {
            remote_list(t.remote.cwd);
            t.dirty_remote = FALSE;
        }
        return;
    }
    q->state = ST_ACTIVE;
    q->pct = 0;
    g_atomic_int_set(&q->cancel, 0);
    t.active = q;
    engine_transfer(t.conn, q);
}

static void item_finished(Msg *m)
{
    QItem *q = m->item;

    t.active = NULL;
    if (q->remove_when_done) {
        item_remove(q);
    } else if (q->requeue || m->conn_failed) {
        q->requeue = FALSE;
        q->state = ST_PENDING;
        q->pct = 0;
        g_queue_push_head(&t.pending, q);
    } else if (m->skipped) {
        q->state = ST_SKIPPED;
    } else if (m->ok) {
        q->state = ST_DONE;
        q->pct = 100;
        if (q->upload)
            t.dirty_remote = TRUE;
        else
            t.dirty_local = TRUE;
    } else {
        q->state = g_atomic_int_get(&q->cancel) ? ST_CANCELLED : ST_FAILED;
    }
    if (m->conn_failed) {
        /* Do not burn through the whole queue against a dead server. */
        t.paused = TRUE;
        log_line("Transfer connection failed; queue paused (p resumes).");
    }
    queue_pump();
}

static void queue_remove_current(void)
{
    QItem *q = t.queue->len ? t.queue->pdata[t.qcur] : NULL;

    if (!q)
        return;
    if (q == t.active) {
        /* The worker still uses it; it goes away in item_finished(). */
        q->remove_when_done = TRUE;
        g_atomic_int_set(&q->cancel, 1);
    } else {
        g_queue_remove(&t.pending, q);
        item_remove(q);
    }
}

static void queue_clear_done(void)
{
    for (guint i = t.queue->len; i-- > 0;) {
        QItem *q = t.queue->pdata[i];
        if (q->state == ST_DONE || q->state == ST_SKIPPED)
            item_remove(q);
    }
}

static void queue_retry(void)
{
    for (guint i = 0; i < t.queue->len; i++) {
        QItem *q = t.queue->pdata[i];
        if (q->state == ST_FAILED || q->state == ST_CANCELLED) {
            q->state = ST_PENDING;
            q->pct = 0;
            g_queue_push_tail(&t.pending, q);
        }
    }
    queue_pump();
}

static guint queue_waiting(void)
{
    return g_queue_get_length(&t.pending) + (t.active ? 1 : 0);
}

/* -- messages from the engine --------------------------------------- */

static void on_remote_listed(Msg *m)
{
    GPtrArray *list = g_ptr_array_new_with_free_func(entry_free);
    guint skipped = 0;

    for (guint i = 0; i < m->entries->len; i++) {
        Entry *e = m->entries->pdata[i];
        if (!g_utf8_validate(e->name, -1, NULL)) {
            skipped++;
            continue;
        }
        g_ptr_array_add(list, entry_new(e->name, e->size, e->mtime, e->is_dir,
                                        e->is_link));
    }
    panel_set(&t.remote, m->path, list);
    if (skipped) {
        char *s = g_strdup_printf("Skipped %u names that are not valid UTF-8",
                                  skipped);
        log_line(s);
        g_free(s);
    }
}

static void on_message(Msg *m)
{
    gboolean current = m->conn == t.conn;

    switch (m->kind) {
    case M_CONNECTED:
        if (current) {
            t.connected = TRUE;
            log_line("Connected.");
            remote_list(m->path);
            queue_pump();
        }
        break;
    case M_CONNECT_FAILED:
        if (current) {
            char *s = g_strdup_printf("Connection failed: %s", m->text);
            log_line(s);
            g_free(s);
            do_disconnect();
        }
        break;
    case M_LISTED:
        if (current)
            on_remote_listed(m);
        break;
    case M_LIST_FAILED:
        if (current) {
            char *s = g_strdup_printf("Cannot list %s: %s", m->path, m->text);
            log_line(s);
            g_free(s);
            g_clear_pointer(&t.remote.want, g_free);
        }
        break;
    case M_ADD_ITEM:
        queue_append(m->upload, m->local, m->remote, m->size);
        queue_pump();
        break;
    case M_PROGRESS:
        if (m->item->size)
            m->item->pct = (int)MIN(100, m->done * 100 / m->item->size);
        break;
    case M_FINISHED:
        item_finished(m);
        break;
    case M_DELETED:
        log_line(m->text);
        if (!m->conn)
            panel_load_local(t.local.cwd);
        else if (current && t.remote.cwd)
            remote_list(t.remote.cwd);
        if (!m->ok) {
            char *s = g_strdup_printf("%s\n\nThe log shows which ones and why.",
                                      m->text);
            message_box("Some items could not be deleted", s);
            g_free(s);
        }
        break;
    }
    draw();
}

/* -- connecting ----------------------------------------------------- */

static void do_disconnect(void)
{
    Conn *c = t.conn;

    if (!c)
        return;
    if (t.active) {
        t.active->requeue = TRUE;
        g_atomic_int_set(&t.active->cancel, 1);
    }
    t.conn = NULL;
    t.connected = FALSE;
    engine_disconnect(c);
    if (t.remote.entries)
        g_ptr_array_set_size(t.remote.entries, 0);
    g_clear_pointer(&t.remote.cwd, g_free);
    g_hash_table_remove_all(t.remote.marked);
    g_clear_pointer(&t.label, g_free);
    if (t.focus == FOCUS_REMOTE)
        t.focus = FOCUS_LOCAL;
    log_line("Disconnected.");
}

/* Asks before dropping a connection. Returns FALSE to keep it. */
static gboolean confirm_disconnect(void)
{
    if (!t.conn)
        return TRUE;
    return confirm("Disconnect",
                   t.active ? "Disconnect from the current server? A transfer "
                              "is running. It will stop and stay in the queue."
                            : "Disconnect from the current server?",
                   TRUE);
}

static void do_connect(Protocol proto, const char *host, int port,
                       const char *user, const char *key, const char *password)
{
    char *target, *msg;

    if (t.conn) {
        if (!confirm_disconnect())
            return;
        do_disconnect();
    }
#ifndef HAVE_SFTP
    if (proto == PROTO_SFTP) {
        message_box("No SFTP", "This build of Ketch has no SFTP support.");
        return;
    }
#endif
    /* Queued paths belong to the server they were queued for. Letting them run
     * against another one could write files to the wrong place. */
    target = g_strdup_printf("%d://%s@%s:%d", proto, user, host, port);
    if (t.last_target && strcmp(t.last_target, target) && queue_waiting()) {
        t.paused = TRUE;
        log_line("Different server: queue paused. Press p to send its items "
                 "to this server, or remove them.");
    }
    g_free(t.last_target);
    t.last_target = target;

    g_free(t.label);
    t.label = g_strdup_printf("%s://%s%s%s:%d",
                              proto == PROTO_SFTP ? "sftp" : "ftp",
                              user, *user ? "@" : "", host, port);
    msg = g_strdup_printf("Connecting to %s:%d (%s)...", host, port,
                          proto == PROTO_SFTP ? "SFTP" : "FTP");
    log_line(msg);
    g_free(msg);
    t.conn = engine_connect(proto, host, port, user, key, password);
    t.focus = FOCUS_REMOTE;
}

static void connect_dialog(void)
{
    Field f[6];
    Form fm = { f, 6, 0, 2, 5 };
    const char *problem = NULL;

    memset(f, 0, sizeof f);
    f[0].label = "Protocol";
    f[0].choice = TRUE;
    f[0].value = t.f_proto == PROTO_SFTP;
    f[1].label = "Host or IP";
    f[2].label = "Port";
    f[3].label = "Username";
    f[4].label = "Password";
    f[5].label = "SSH key";
    edit_init(&f[1].e, t.f_host, FALSE);
    edit_init(&f[2].e, t.f_port, FALSE);
    edit_init(&f[3].e, t.f_user, FALSE);
    edit_init(&f[4].e, "", TRUE);
    edit_init(&f[5].e, t.f_key, FALSE);
    f[5].disabled = f[0].value == 0;
#ifndef HAVE_SFTP
    f[0].value = 0;
    f[5].disabled = TRUE;
#endif

    while (form_run("Connect",
                    "Leave the password empty to be asked only if the server "
                    "needs one. Leave the key empty to use ssh-agent and "
                    "~/.ssh as ssh does.", &fm)) {
        char *host_text = edit_text(&f[1].e), *port = edit_text(&f[2].e);
        char *user = edit_text(&f[3].e), *pass = edit_text(&f[4].e);
        char *key = edit_text(&f[5].e);
        Protocol proto = f[0].value ? PROTO_SFTP : PROTO_FTP;
        const char *host = engine_strip_scheme(g_strstrip(host_text), &proto);
        Saved *s;

        if ((proto == PROTO_SFTP) != f[0].value) {  /* typed a scheme */
            f[0].value = proto == PROTO_SFTP;
            form_proto_changed(&fm);
            g_free(port);
            port = edit_text(&f[2].e);
        }
        s = hosts_check("connection", proto, host, port, user,
                        f[5].disabled && proto == PROTO_FTP ? "" : key,
                        NULL, -1, &problem);
        if (s) {
            t.f_proto = proto;
            g_free(t.f_host);
            t.f_host = g_strdup(s->host);
            g_free(t.f_port);
            t.f_port = g_strdup(port);
            g_free(t.f_user);
            t.f_user = g_strdup(s->user);
            g_free(t.f_key);
            t.f_key = g_strdup(s->key);
            do_connect(s->proto, s->host, s->port, s->user, s->key, pass);
            saved_free(s);
        }
        secret_free(pass);
        g_free(host_text);
        g_free(port);
        g_free(user);
        g_free(key);
        if (!problem)
            break;
        message_box("Can't connect yet", problem);
        problem = NULL;
    }
    form_free(&fm);
}

/* Adds a host (editing < 0) or changes entry editing of list. */
static void host_form(GPtrArray *list, int editing)
{
    Field f[6];
    Form fm = { f, 6, 1, 3, 5 };
    const Saved *init = editing >= 0 ? list->pdata[editing] : NULL;
    char port[16];
    const char *problem = NULL;

    memset(f, 0, sizeof f);
    f[0].label = "Name";
    f[1].label = "Protocol";
    f[1].choice = TRUE;
    f[2].label = "Host or IP";
    f[3].label = "Port";
    f[4].label = "Username";
    f[5].label = "SSH key";
    if (init) {
        g_snprintf(port, sizeof port, "%d", init->port);
        edit_init(&f[0].e, init->name, FALSE);
        f[1].value = init->proto == PROTO_SFTP;
        edit_init(&f[2].e, init->host, FALSE);
        edit_init(&f[3].e, port, FALSE);
        edit_init(&f[4].e, init->user, FALSE);
        edit_init(&f[5].e, init->key, FALSE);
    } else {
        edit_init(&f[0].e, t.f_host, FALSE);
        f[1].value = t.f_proto == PROTO_SFTP;
        edit_init(&f[2].e, t.f_host, FALSE);
        edit_init(&f[3].e, t.f_port, FALSE);
        edit_init(&f[4].e, t.f_user, FALSE);
        edit_init(&f[5].e, t.f_key, FALSE);
    }
    f[5].disabled = f[1].value == 0;

    while (form_run(editing < 0 ? "New host" : "Edit host",
                    "Passwords and passphrases are never saved. Ketch asks "
                    "when the login needs one.", &fm)) {
        char *name = edit_text(&f[0].e), *host = edit_text(&f[2].e);
        char *p = edit_text(&f[3].e), *user = edit_text(&f[4].e);
        char *key = edit_text(&f[5].e);
        Saved *s = hosts_check(name, f[1].value ? PROTO_SFTP : PROTO_FTP, host,
                               p, user, key, list, editing, &problem);
        char *err = NULL;

        g_free(name);
        g_free(host);
        g_free(p);
        g_free(user);
        g_free(key);
        if (!s) {
            message_box("This host can't be saved yet", problem);
            continue;
        }
        if (editing >= 0)
            g_ptr_array_remove_index(list, (guint)editing);
        g_ptr_array_add(list, s);
        g_ptr_array_sort(list, saved_cmp);
        if (!hosts_save(list, &err)) {
            message_box("Could not save connections", err);
            g_free(err);
        }
        break;
    }
    form_free(&fm);
}

static void connect_saved(const Saved *s)
{
    g_free(t.f_host);
    t.f_host = g_strdup(s->host);
    g_free(t.f_port);
    t.f_port = g_strdup_printf("%d", s->port);
    g_free(t.f_user);
    t.f_user = g_strdup(s->user);
    g_free(t.f_key);
    t.f_key = g_strdup(s->key);
    t.f_proto = s->proto;
    do_connect(s->proto, s->host, s->port, s->user,
               s->proto == PROTO_SFTP ? s->key : "", NULL);
}

static void hosts_dialog(void)
{
    GPtrArray *list = hosts_load();
    int cur = 0, top = 0;

    for (;;) {
        int w = MIN(COLS - 2, 78), h = MIN(LINES - 2, 20), y0, x0, rows;
        wint_t ch;
        int r;

        draw();
        curs_set(0);
        frame(h, w, "Saved hosts", &y0, &x0);
        rows = h - 4;
        cur = CLAMP(cur, 0, MAX((int)list->len - 1, 0));
        if (cur < top)
            top = cur;
        if (cur >= top + rows)
            top = cur - rows + 1;
        if (!list->len)
            put(y0 + 2, x0 + 2, w - 4,
                "No saved hosts yet. Press n to add one.", FALSE);
        for (int i = 0; i < rows && top + i < (int)list->len; i++) {
            Saved *s = list->pdata[top + i];
            char *addr = g_strdup_printf("%s://%s%s%s:%d%s",
                                         s->proto == PROTO_FTP ? "ftp" : "sftp",
                                         s->user, *s->user ? "@" : "", s->host,
                                         s->port, *s->key ? "  (key)" : "");
            int nw = MIN((w - 4) / 3, 24);

            if (top + i == cur)
                attron(A_REVERSE);
            put(y0 + 1 + i, x0 + 2, nw, s->name, FALSE);
            put(y0 + 1 + i, x0 + 2 + nw, 2, "", FALSE);
            put(y0 + 1 + i, x0 + 4 + nw, w - 6 - nw, addr, FALSE);
            attroff(A_REVERSE);
            g_free(addr);
        }
        attron(A_BOLD);
        put(y0 + h - 2, x0 + 2, w - 4,
            "Enter: connect  n: new  e: edit  d: delete  Esc: close", TRUE);
        attroff(A_BOLD);
        refresh();

        r = modal_key(&ch);
        if (r == KEY_CODE_YES) {
            if (ch == KEY_UP)
                cur--;
            else if (ch == KEY_DOWN)
                cur++;
            else if (ch == KEY_PPAGE)
                cur -= rows;
            else if (ch == KEY_NPAGE)
                cur += rows;
            else if (ch == KEY_HOME)
                cur = 0;
            else if (ch == KEY_END)
                cur = (int)list->len - 1;
            else if (ch == KEY_ENTER && list->len) {
                Saved *s = saved_copy(list->pdata[cur], NULL);
                g_ptr_array_unref(list);
                connect_saved(s);
                saved_free(s);
                return;
            } else if (ch == KEY_DC && list->len) {
                ch = 'd';
                r = OK;
            }
        }
        if (r != OK)
            continue;
        if (ch == 27 || ch == 'q')
            break;
        if ((ch == '\n' || ch == '\r') && list->len) {
            Saved *s = saved_copy(list->pdata[cur], NULL);
            g_ptr_array_unref(list);
            connect_saved(s);
            saved_free(s);
            return;
        }
        if (ch == 'n' || ch == 'a') {
            host_form(list, -1);
        } else if (ch == 'e' && list->len) {
            host_form(list, cur);
        } else if (ch == 'd' && list->len) {
            Saved *s = list->pdata[cur];
            char *q = g_strdup_printf("Delete the saved host \"%s\"?", s->name);
            if (confirm("Delete host", q, FALSE)) {
                char *err = NULL;
                g_ptr_array_remove_index(list, (guint)cur);
                if (!hosts_save(list, &err)) {
                    message_box("Could not save connections", err);
                    g_free(err);
                }
            }
            g_free(q);
        }
    }
    g_ptr_array_unref(list);
}

/* -- copying and deleting ------------------------------------------- */

static void enqueue_path(gboolean upload, const char *src, const char *dst,
                         gboolean is_dir, guint64 size)
{
    if (is_dir)
        engine_expand(t.conn, upload, src, dst);
    else if (upload)
        queue_append(TRUE, src, dst, size);
    else
        queue_append(FALSE, dst, src, size);
}

static void copy_selection(void)
{
    Panel *src = t.focus == FOCUS_REMOTE ? &t.remote : &t.local;
    Panel *dst = src->remote ? &t.local : &t.remote;
    GPtrArray *items;

    if (t.focus == FOCUS_QUEUE)
        return;
    if (!t.connected || !dst->cwd || !src->cwd) {
        message_box("Not connected",
                    "Connect to a server first: F2 or o to type its address, "
                    "F3 or h for saved hosts.");
        return;
    }
    items = panel_selected(src);
    if (!items->len) {
        g_ptr_array_unref(items);
        return;
    }
    /* Existing files are dealt with one by one as they are reached: see
     * ui_ask_overwrite(). */
    for (guint i = 0; i < items->len; i++) {
        Entry *e = items->pdata[i];
        char *base = g_path_get_basename(e->name);
        char *d = path_join(dst->cwd, base);

        enqueue_path(!src->remote, e->name, d, e->is_dir, e->size);
        g_free(base);
        g_free(d);
    }
    g_hash_table_remove_all(src->marked);
    g_ptr_array_unref(items);
    queue_pump();
}

static void delete_selection(void)
{
    Panel *p = t.focus == FOCUS_REMOTE ? &t.remote : &t.local;
    GPtrArray *items;
    GString *text;
    gboolean has_dir = FALSE;

    if (t.focus == FOCUS_QUEUE) {
        queue_remove_current();
        return;
    }
    if (p->remote && !t.connected)
        return;
    items = panel_selected(p);
    if (!items->len) {
        g_ptr_array_unref(items);
        return;
    }
    text = g_string_new(NULL);
    g_string_append_printf(text, "Delete %u item(s) from %s?\n\n", items->len,
                           p->remote ? "the server" : "this computer");
    for (guint i = 0; i < items->len; i++) {
        Entry *e = items->pdata[i];
        char *base = g_path_get_basename(e->name);
        if (e->is_dir && !e->is_link)
            has_dir = TRUE;
        if (i < 8)
            g_string_append_printf(text, "  %s%s\n", base,
                                   e->is_dir && !e->is_link ? "/" : "");
        else if (i == 8)
            g_string_append_printf(text, "  ...and %u more\n", items->len - 8);
        g_free(base);
    }
    g_string_append(text, has_dir ? "\nFolders are deleted with everything "
                                    "inside them. This cannot be undone."
                                  : "\nThis cannot be undone.");
    if (!confirm("Delete", text->str, FALSE)) {
        g_ptr_array_unref(items);
    } else {
        g_hash_table_remove_all(p->marked);
        if (p->remote)
            engine_delete_remote(t.conn, items);
        else
            engine_delete_local(items);
    }
    g_string_free(text, TRUE);
}

static void goto_dialog(void)
{
    Panel *p = t.focus == FOCUS_REMOTE ? &t.remote : &t.local;
    char *path;

    if (t.focus == FOCUS_QUEUE || (p->remote && !t.connected))
        return;
    path = input_box("Go to folder",
                     p->remote ? "Folder on the server (a full path, or one "
                                 "relative to the current folder):"
                               : "Folder on this computer (a full path, ~/..., "
                                 "or one relative to the current folder):",
                     p->cwd, FALSE);
    if (path && *g_strstrip(path)) {
        char *full;

        if (!p->remote && (!strcmp(path, "~") || g_str_has_prefix(path, "~/"))) {
            full = g_strconcat(g_get_home_dir(), path + 1, NULL);
            g_free(path);
            path = full;
        }
        /* Only tidies the text (removes .. and //); links are not resolved. */
        full = g_canonicalize_filename(path, p->cwd);
        panel_navigate(p, full);
        g_free(full);
    }
    g_free(path);
}

/* -- help ----------------------------------------------------------- */

static const char help_text[] =
    "Moving around\n"
    "  Tab           next area: local, remote, queue\n"
    "  Left / Right  local / remote panel\n"
    "  Up, Down, PgUp, PgDn, Home, End\n"
    "  Enter         open a folder (on a file: copy it)\n"
    "  Backspace     parent folder\n"
    "  g             go to a folder by typing its path\n"
    "  r, Ctrl-R     refresh\n"
    "\n"
    "Files\n"
    "  Space, Ins    mark or unmark, then move down\n"
    "  *             mark all, or unmark all\n"
    "  F5, c         copy marked items (or the one under the cursor)\n"
    "                to the folder shown in the other panel\n"
    "  F8, d, Del    delete marked items (asks first)\n"
    "\n"
    "Connections\n"
    "  F2, o         connect to a server\n"
    "  F3, h         saved hosts: connect, add, edit, delete\n"
    "  F9, x         disconnect\n"
    "\n"
    "Queue\n"
    "  p             pause or resume\n"
    "  Del, d        (in the queue) remove an item or stop it\n"
    "  R             retry failed and cancelled items\n"
    "  C             clear finished items\n"
    "\n"
    "  F1, ?         this help        F10, q   quit";

static void help_dialog(void)
{
    for (;;) {
        GPtrArray *lines = wrap(help_text, MIN(COLS - 6, 70));
        int w = MIN(COLS - 2, 74), h = MIN((int)lines->len + 4, LINES), y0, x0;
        wint_t ch;
        int r;

        draw();
        frame(h, w, "Ketch keys", &y0, &x0);
        for (guint i = 0; i < lines->len && (int)i < h - 4; i++)
            put(y0 + 1 + (int)i, x0 + 2, w - 4, lines->pdata[i], FALSE);
        attron(A_BOLD);
        put(y0 + h - 2, x0 + 2, w - 4, "Any key closes", TRUE);
        attroff(A_BOLD);
        g_ptr_array_unref(lines);
        refresh();
        r = modal_key(&ch);
        if (!(r == KEY_CODE_YES && ch == KEY_RESIZE))
            break;
    }
}

/* -- drawing -------------------------------------------------------- */

static void draw_header(int y, int x, int w, const char *title, gboolean active)
{
    mvhline(y, x, ACS_HLINE, w);
    if (active)
        attron(A_REVERSE);
    put(y, x + 1, MIN(text_width(title), w - 2), title, FALSE);
    attroff(A_REVERSE);
}

static void draw_panel(Panel *p, int y, int x, int w, int h, gboolean focus)
{
    Entry *e;
    gboolean show_date = w >= 58;
    int namew = w - 1 - 10 - (show_date ? 17 : 0);

    p->height = h;
    if (p->cur < p->top)
        p->top = p->cur;
    if (p->cur >= p->top + h)
        p->top = p->cur - h + 1;
    if (p->remote && !p->cwd) {
        for (int i = 0; i < h; i++)
            put(y + i, x, w, "", FALSE);
        attron(A_DIM);
        put(y + 1, x + 1, w - 2, t.conn ? "Connecting..." : "Not connected.",
            FALSE);
        if (!t.conn) {
            put(y + 3, x + 1, w - 2, "F2 or o: connect to a server", FALSE);
            put(y + 4, x + 1, w - 2, "F3 or h: saved hosts", FALSE);
        }
        attroff(A_DIM);
        return;
    }
    for (int i = 0; i < h; i++) {
        int idx = p->top + i;
        gboolean marked;
        char *name, *size, date[32] = "";

        e = panel_entry(p, idx);
        if (!e) {
            put(y + i, x, w, "", FALSE);
            continue;
        }
        marked = g_hash_table_contains(p->marked, e->name);
        name = g_strconcat(marked ? "*" : " ", e->name,
                           e->is_dir && strcmp(e->name, "..") ? "/" : "",
                           e->is_link ? " @" : "", NULL);
        size = e->is_dir ? g_strdup(strcmp(e->name, "..") ? "<DIR>" : "")
                         : g_format_size(e->size);
        if (show_date && e->mtime) {
            time_t tt = (time_t)e->mtime;
            struct tm tm;
            if (localtime_r(&tt, &tm))
                strftime(date, sizeof date, "%Y-%m-%d %H:%M", &tm);
        }
        if (idx == p->cur && focus)
            attron(A_REVERSE);
        else if (idx == p->cur)
            attron(A_UNDERLINE);
        if (marked)
            attron(t.colors ? COLOR_PAIR(C_MARK) | A_BOLD : A_BOLD);
        else if (e->is_dir && t.colors)
            attron(COLOR_PAIR(C_DIR) | A_BOLD);
        else if (e->is_dir)
            attron(A_BOLD);
        put(y + i, x, namew, name, FALSE);
        put(y + i, x + namew, 11, size, TRUE);
        if (show_date)
            put(y + i, x + namew + 11, 17, date, TRUE);
        if (w > namew + 11 + (show_date ? 17 : 0))
            put(y + i, x + namew + 11 + (show_date ? 17 : 0),
                w - namew - 11 - (show_date ? 17 : 0), "", FALSE);
        attrset(A_NORMAL);
        g_free(name);
        g_free(size);
    }
}

static void draw_queue(int y, int w, int h)
{
    gboolean focus = t.focus == FOCUS_QUEUE;

    t.qheight = h;
    t.qcur = CLAMP(t.qcur, 0, MAX((int)t.queue->len - 1, 0));
    if (t.qcur < t.qtop)
        t.qtop = t.qcur;
    if (t.qcur >= t.qtop + h)
        t.qtop = t.qcur - h + 1;
    if (t.qtop > 0 && t.qtop + h > (int)t.queue->len)
        t.qtop = MAX((int)t.queue->len - h, 0);
    for (int i = 0; i < h; i++) {
        int idx = t.qtop + i;
        QItem *q = idx < (int)t.queue->len ? t.queue->pdata[idx] : NULL;
        char *what, *status, *size;
        int sw = 17;

        if (!q) {
            if (i == 0 && !t.queue->len) {
                attron(A_DIM);
                put(y, 0, w, " Nothing queued. Mark files and press F5 or c "
                             "to copy them to the other side.", FALSE);
                attroff(A_DIM);
            } else {
                put(y + i, 0, w, "", FALSE);
            }
            continue;
        }
        what = g_strdup_printf(" %s %s %s %s",
                               q->upload ? (t.utf8 ? "\u2191" : "^")
                                         : (t.utf8 ? "\u2193" : "v"),
                               q->upload ? q->local : q->remote,
                               t.utf8 ? "\u2192" : "->",
                               q->upload ? q->remote : q->local);
        status = q->state == ST_ACTIVE
                     ? g_strdup_printf("%s %3d%%", state_text(q), q->pct)
                     : g_strdup(state_text(q));
        size = g_format_size(q->size);
        if (idx == t.qcur && focus)
            attron(A_REVERSE);
        if (q->state == ST_FAILED && t.colors)
            attron(COLOR_PAIR(C_ERR));
        else if (q->state == ST_DONE)
            attron(A_DIM);
        put(y + i, 0, w - sw - 10, what, FALSE);
        put(y + i, w - sw - 10, 10, size, TRUE);
        put(y + i, w - sw, sw, status, TRUE);
        attrset(A_NORMAL);
        g_free(what);
        g_free(status);
        g_free(size);
    }
}

static void draw_keybar(int y)
{
    static const char *const keys[][2] = {
        { "1", "Help" }, { "2", "Connect" }, { "3", "Hosts" }, { "5", "Copy" },
        { "8", "Delete" }, { "9", "Disconn" }, { "10", "Quit" },
    };
    int x = 0;

    move(y, 0);
    clrtoeol();
    for (gsize i = 0; i < G_N_ELEMENTS(keys) && x < COLS; i++) {
        int kw = (int)strlen(keys[i][0]), lw = (int)strlen(keys[i][1]) + 1;

        if (x + kw + lw > COLS)
            break;
        attron(A_BOLD);
        put(y, x, kw, keys[i][0], FALSE);
        attroff(A_BOLD);
        attron(t.colors ? COLOR_PAIR(C_KEY) : A_REVERSE);
        put(y, x + kw, lw, keys[i][1], FALSE);
        attrset(A_NORMAL);
        x += kw + lw + 1;
    }
}

static void draw(void)
{
    int loglines, qlines, prows, half, y;
    char *title, *right;
    char *ltitle, *rtitle, *qtitle;

    erase();
    curs_set(0);
    if (COLS < MIN_COLS || LINES < MIN_LINES) {
        put(0, 0, COLS, "Ketch: the terminal is too small.", FALSE);
        title = g_strdup_printf("Make it at least %dx%d.", MIN_COLS, MIN_LINES);
        put(1, 0, COLS, title, FALSE);
        g_free(title);
        refresh();
        return;
    }
    loglines = LINES >= 30 ? 5 : 3;
    qlines = LINES >= 30 ? 6 : 3;
    prows = LINES - 1 - loglines - 1 - 1 - qlines - 1;

    /* title bar */
    attron(t.colors ? COLOR_PAIR(C_BAR) : A_REVERSE);
    title = g_strdup_printf(" Ketch  %s", t.connected ? t.label
                                         : t.conn ? "connecting..."
                                                  : "not connected");
    right = g_strdup_printf("%s F1 help ", t.paused ? "QUEUE PAUSED " : "");
    put(0, 0, COLS - text_width(right), title, FALSE);
    put(0, COLS - text_width(right), text_width(right), right, FALSE);
    attrset(A_NORMAL);
    g_free(title);
    g_free(right);

    /* log, newest at the bottom */
    for (int i = 0; i < loglines; i++) {
        int idx = (int)t.log->len - loglines + i;
        attron(A_DIM);
        put(1 + i, 0, COLS, idx >= 0 ? t.log->pdata[idx] : "", FALSE);
        attroff(A_DIM);
    }

    /* panels */
    y = 1 + loglines;
    half = COLS / 2;
    ltitle = g_strdup_printf(" Local: %s ", t.local.cwd ? t.local.cwd : "");
    rtitle = g_strdup_printf(" Remote: %s ", t.remote.cwd ? t.remote.cwd : "");
    if (g_hash_table_size(t.local.marked)) {
        char *s = g_strdup_printf("%s[%u marked] ", ltitle,
                                  g_hash_table_size(t.local.marked));
        g_free(ltitle);
        ltitle = s;
    }
    if (g_hash_table_size(t.remote.marked)) {
        char *s = g_strdup_printf("%s[%u marked] ", rtitle,
                                  g_hash_table_size(t.remote.marked));
        g_free(rtitle);
        rtitle = s;
    }
    draw_header(y, 0, half, ltitle, t.focus == FOCUS_LOCAL);
    draw_header(y, half + 1, COLS - half - 1, rtitle, t.focus == FOCUS_REMOTE);
    mvaddch(y, half, ACS_TTEE);
    mvvline(y + 1, half, ACS_VLINE, prows);
    draw_panel(&t.local, y + 1, 0, half, prows, t.focus == FOCUS_LOCAL);
    draw_panel(&t.remote, y + 1, half + 1, COLS - half - 1, prows,
               t.focus == FOCUS_REMOTE);
    g_free(ltitle);
    g_free(rtitle);

    /* queue */
    y += 1 + prows;
    qtitle = g_strdup_printf(" Queue: %u pending%s ", queue_waiting(),
                             t.paused ? " (paused: p resumes)" : "");
    draw_header(y, 0, COLS, qtitle, t.focus == FOCUS_QUEUE);
    mvaddch(y, half, ACS_BTEE);
    g_free(qtitle);
    draw_queue(y + 1, COLS, qlines);

    draw_keybar(LINES - 1);
    refresh();
}

/* -- keys ----------------------------------------------------------- */

static void request_quit(void)
{
    guint n = queue_waiting();

    if (n) {
        char *q = g_strdup_printf("%u transfer(s) have not finished. Quit "
                                  "anyway? Partly downloaded files are not "
                                  "kept.", n);
        gboolean ok = confirm("Quit", q, FALSE);
        g_free(q);
        if (!ok)
            return;
    }
    g_main_loop_quit(t.loop);
}

static void open_current(Panel *p)
{
    Entry *e = panel_entry(p, p->cur);
    char *full;

    if (!e)
        return;
    if (!strcmp(e->name, "..")) {
        panel_up(p);
    } else if (e->is_dir) {
        full = path_join(p->cwd, e->name);
        panel_navigate(p, full);
        g_free(full);
    } else {
        copy_selection();
    }
}

static void toggle_mark(Panel *p)
{
    Entry *e = panel_entry(p, p->cur);

    if (e && strcmp(e->name, "..")) {
        if (!g_hash_table_remove(p->marked, e->name))
            g_hash_table_add(p->marked, g_strdup(e->name));
    }
    panel_move(p, 1);
}

static void toggle_all(Panel *p)
{
    if (g_hash_table_size(p->marked)) {
        g_hash_table_remove_all(p->marked);
        return;
    }
    for (guint i = 0; p->entries && i < p->entries->len; i++) {
        Entry *e = p->entries->pdata[i];
        if (strcmp(e->name, ".."))
            g_hash_table_add(p->marked, g_strdup(e->name));
    }
}

static void disconnect_key(void)
{
    if (t.conn && confirm_disconnect())
        do_disconnect();
}

static void handle_key(int r, wint_t ch)
{
    Panel *p = t.focus == FOCUS_REMOTE ? &t.remote : &t.local;
    gboolean in_panel = t.focus != FOCUS_QUEUE &&
                        (!p->remote || p->cwd);

    if (r == KEY_CODE_YES) {
        switch (ch) {
        case KEY_F(1):  help_dialog(); return;
        case KEY_F(2):  connect_dialog(); return;
        case KEY_F(3):  hosts_dialog(); return;
        case KEY_F(5):  copy_selection(); return;
        case KEY_F(8):
        case KEY_DC:    delete_selection(); return;
        case KEY_F(9):  disconnect_key(); return;
        case KEY_F(10): request_quit(); return;
        case KEY_BTAB:  t.focus = (t.focus + 2) % 3; return;
        case KEY_LEFT:  t.focus = FOCUS_LOCAL; return;
        case KEY_RIGHT: t.focus = FOCUS_REMOTE; return;
        case KEY_IC:    if (in_panel) toggle_mark(p); return;
        case KEY_BACKSPACE: if (in_panel) panel_up(p); return;
        case KEY_ENTER: if (in_panel) open_current(p); return;
        }
        if (t.focus == FOCUS_QUEUE) {
            int n = (int)t.queue->len;
            switch (ch) {
            case KEY_UP:    t.qcur--; break;
            case KEY_DOWN:  t.qcur++; break;
            case KEY_PPAGE: t.qcur -= t.qheight; break;
            case KEY_NPAGE: t.qcur += t.qheight; break;
            case KEY_HOME:  t.qcur = 0; break;
            case KEY_END:   t.qcur = n - 1; break;
            }
            t.qcur = CLAMP(t.qcur, 0, MAX(n - 1, 0));
        } else if (in_panel) {
            switch (ch) {
            case KEY_UP:    panel_move(p, -1); break;
            case KEY_DOWN:  panel_move(p, 1); break;
            case KEY_PPAGE: panel_move(p, -MAX(p->height - 1, 1)); break;
            case KEY_NPAGE: panel_move(p, MAX(p->height - 1, 1)); break;
            case KEY_HOME:  p->cur = 0; break;
            case KEY_END:   panel_move(p, 1 << 30); break;
            }
        }
        return;
    }

    switch (ch) {
    case '\t':  t.focus = (t.focus + 1) % 3; return;
    case '?':   help_dialog(); return;
    case 'o':   connect_dialog(); return;
    case 'h':   hosts_dialog(); return;
    case 'c':   copy_selection(); return;
    case 'd':   delete_selection(); return;
    case 'x':   disconnect_key(); return;
    case 'q':   request_quit(); return;
    case 'g':   goto_dialog(); return;
    case 'p':
        t.paused = !t.paused;
        log_line(t.paused ? "Queue paused." : "Queue resumed.");
        queue_pump();
        return;
    case 'R':   queue_retry(); return;
    case 'C':   queue_clear_done(); return;
    case 'r':
    case KCTRL('r'):
        if (t.focus == FOCUS_QUEUE) {
            panel_refresh(&t.local);
            panel_refresh(&t.remote);
        } else {
            panel_refresh(p);
        }
        return;
    case KCTRL('l'):
        clear();
        return;
    }
    if (!in_panel)
        return;
    switch (ch) {
    case ' ':   toggle_mark(p); break;
    case '*':   toggle_all(p); break;
    case '\n':
    case '\r':  open_current(p); break;
    case 127:
    case KCTRL('h'): panel_up(p); break;
    }
}

static gboolean on_stdin(gint fd, GIOCondition cond, gpointer ud)
{
    wint_t ch;
    int r;

    (void)fd; (void)ud;
    if (cond & (G_IO_HUP | G_IO_ERR)) {
        g_main_loop_quit(t.loop);
        return G_SOURCE_REMOVE;
    }
    while ((r = get_wch(&ch)) != ERR) {
        if (r == KEY_CODE_YES && ch == KEY_RESIZE)
            continue;
        handle_key(r, ch);
    }
    draw();
    return G_SOURCE_CONTINUE;
}

static void on_signal(int sig)
{
    int saved = errno;
    char c = 1;

    if (sig == SIGWINCH)
        got_winch = 1;
    else
        got_quit = 1;
    if (write(sig_pipe[1], &c, 1) < 0) {
        /* the pipe is full, so a wake-up is already pending */
    }
    errno = saved;
}

static gboolean on_sig_pipe(gint fd, GIOCondition cond, gpointer ud)
{
    char buf[64];

    (void)cond; (void)ud;
    while (read(fd, buf, sizeof buf) > 0)
        ;
    if (got_quit) {
        g_main_loop_quit(t.loop);
        return G_SOURCE_REMOVE;
    }
    if (got_winch) {
        got_winch = 0;
        check_resize();
        draw();
    }
    return G_SOURCE_CONTINUE;
}

/* Signals are caught here rather than with GLib, so that Ctrl-C also gets
 * through while a dialog has the keyboard. */
static void catch_signals(void)
{
    struct sigaction sa;
    static const int sigs[] = { SIGINT, SIGTERM, SIGHUP, SIGWINCH };

    if (pipe(sig_pipe) != 0)
        return;
    g_unix_set_fd_nonblocking(sig_pipe[0], TRUE, NULL);
    g_unix_set_fd_nonblocking(sig_pipe[1], TRUE, NULL);
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    for (gsize i = 0; i < G_N_ELEMENTS(sigs); i++)
        sigaction(sigs[i], &sa, NULL);
    g_unix_fd_add(sig_pipe[0], G_IO_IN, on_sig_pipe, NULL);
}

/* -- start-up ------------------------------------------------------- */

static void usage(FILE *out)
{
    fprintf(out,
        "Usage: ketch-tui [ADDRESS | SAVED-HOST]\n"
        "\n"
        "A terminal FTP and SFTP client. ADDRESS is [sftp://|ftp://][user@]host"
        "[:port];\n"
        "without a scheme SFTP is used. SAVED-HOST is the name of a host saved "
        "in Ketch.\n"
        "Inside the program, press F1 or ? for the keys.\n"
        "\n"
        "  -h, --help      show this help\n"
        "  -V, --version   show the version\n");
}

/* Connects to what the command line names: a saved host, or an address. */
static gboolean connect_arg(const char *arg)
{
    GPtrArray *list = hosts_load();
    Protocol proto = PROTO_SFTP;
    const char *rest;
    char *user = NULL, *host, *colon, *at;
    int port = 0;

    for (guint i = 0; i < list->len; i++) {
        Saved *s = list->pdata[i];
        if (!strcmp(s->name, arg)) {
            connect_saved(s);
            g_ptr_array_unref(list);
            return TRUE;
        }
    }
    g_ptr_array_unref(list);

    rest = engine_strip_scheme(arg, &proto);
    host = g_strdup(rest);
    if (strchr(host, '/'))
        *strchr(host, '/') = 0;
    if ((at = strrchr(host, '@'))) {
        *at = 0;
        user = g_strdup(host);
        memmove(host, at + 1, strlen(at + 1) + 1);
    }
    if (host[0] == '[' && strchr(host, ']')) {          /* [IPv6]:port */
        char *end = strchr(host, ']');
        if (end[1] == ':')
            port = atoi(end + 2);
        *end = 0;
        memmove(host, host + 1, strlen(host));
    } else if ((colon = strrchr(host, ':')) && strchr(host, ':') == colon) {
        port = atoi(colon + 1);
        *colon = 0;
    }
    if (!port)
        port = proto == PROTO_SFTP ? 22 : 21;
    if (!*host || port < 1 || port > 65535) {
        g_free(user);
        g_free(host);
        return FALSE;
    }
    t.f_proto = proto;
    g_free(t.f_host);
    t.f_host = g_strdup(host);
    g_free(t.f_port);
    t.f_port = g_strdup_printf("%d", port);
    g_free(t.f_user);
    t.f_user = g_strdup(user ? user : "");
    do_connect(proto, host, port, user ? user : "", NULL, NULL);
    g_free(user);
    g_free(host);
    return TRUE;
}

int main(int argc, char **argv)
{
    static const EngineUI ui = {
        on_message, log_line, ui_confirm_hostkey, ui_ask_secret,
        ui_ask_overwrite
    };
    const char *arg = NULL;
    char *cwd;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(stdout);
            return 0;
        }
        if (!strcmp(argv[i], "-V") || !strcmp(argv[i], "--version")) {
            printf("ketch-tui %s\n", KETCH_VERSION);
            return 0;
        }
        if (argv[i][0] == '-' || arg) {
            usage(stderr);
            return 2;
        }
        arg = argv[i];
    }
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "ketch-tui: needs to run in a terminal\n");
        return 1;
    }

    setlocale(LC_ALL, "");
    t.utf8 = !strcmp(nl_langinfo(CODESET), "UTF-8");
    g_set_prgname("ketch-tui");
    t.log = g_ptr_array_new_with_free_func(g_free);
    t.queue = g_ptr_array_new();
    g_queue_init(&t.pending);
    t.local.marked = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    t.remote.marked = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    t.remote.remote = TRUE;
    t.f_proto = PROTO_SFTP;
#ifndef HAVE_SFTP
    t.f_proto = PROTO_FTP;
#endif
    t.f_port = g_strdup(t.f_proto == PROTO_SFTP ? "22" : "21");
    t.f_host = g_strdup("");
    t.f_user = g_strdup("");
    t.f_key = g_strdup("");
    if (!engine_init(&ui))
        return 1;

    /* A short Esc delay, so Esc closes dialogs without a pause. */
    setenv("ESCDELAY", "25", 0);
    initscr();
    cbreak();
    noecho();
    nonl();
    keypad(stdscr, TRUE);
    timeout(0);
    curs_set(0);
    if (has_colors()) {
        start_color();
        use_default_colors();
        init_pair(C_DIR, COLOR_CYAN, -1);
        init_pair(C_MARK, COLOR_YELLOW, -1);
        init_pair(C_BAR, COLOR_BLACK, COLOR_CYAN);
        init_pair(C_KEY, COLOR_BLACK, COLOR_CYAN);
        init_pair(C_ERR, COLOR_RED, -1);
        t.colors = TRUE;
    }

    cwd = g_get_current_dir();
    panel_load_local(cwd);
    g_free(cwd);
    log_line("Ready. Press F1 or ? for help.");
    if (arg && !connect_arg(arg))
        log_line("That is neither a saved host nor an address.");

    t.loop = g_main_loop_new(NULL, FALSE);
    g_unix_fd_add(STDIN_FILENO, G_IO_IN | G_IO_HUP | G_IO_ERR, on_stdin, NULL);
    catch_signals();
    draw();
    g_main_loop_run(t.loop);

    /* Stop a running transfer and give it a moment to clean up, so that no
     * half-downloaded .part file is left behind. Any question a worker asks
     * now is answered with Cancel. */
    got_quit = 1;
    if (t.active)
        g_atomic_int_set(&t.active->cancel, 1);
    if (t.conn) {
        Conn *c = t.conn;
        t.conn = NULL;
        t.connected = FALSE;
        engine_disconnect(c);
    }
    for (int i = 0; t.active && i < 150; i++) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(20000);
    }
    endwin();
    engine_exit();
    return 0;
}
