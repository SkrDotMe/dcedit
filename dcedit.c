/* dcedit - a text editor in the style of MS-DOS Edit for Linux terminals.
 *
 * One C file, libc only.  It is made for use over SSH: the screen is drawn
 * into a cell buffer and only the cells that changed are sent.
 *
 * Contents:  1 utilities   2 UTF-8      3 text buffer   4 undo
 *            5 colours     6 screen     7 input         8 syntax colours
 *            9 files      10 drawing   11 dialogs      12 search
 *           13 commands   14 menus     15 main
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <regex.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#define DCKIT_IMPLEMENTATION
#include "dckit.h"

#define VERSION "1.3.0"
#define LEN(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* ---- 1 utilities ------------------------------------------------------ */

static void die(const char *why) __attribute__((noreturn));

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q)
        die("out of memory");
    return q;
}

static void *xmalloc(size_t n) { return xrealloc(NULL, n); }

static void *xcalloc(size_t n, size_t sz)
{
    void *p = calloc(n ? n : 1, sz);
    if (!p)
        die("out of memory");
    return p;
}

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    return memcpy(xmalloc(n), s, n);
}

static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }
static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? imax(lo, hi) : v; }

/* growing byte string */
typedef struct {
    char  *s;
    size_t n, cap;
} Str;

static void str_add(Str *b, const char *s, size_t n)
{
    if (b->n + n > b->cap) {
        b->cap = (b->n + n) * 2 + 64;
        b->s = xrealloc(b->s, b->cap);
    }
    if (n)
        memcpy(b->s + b->n, s, n);
    b->n += n;
}

static void str_puts(Str *b, const char *s) { str_add(b, s, strlen(s)); }

static const char *base_name(const char *p)
{
    const char *s = strrchr(p, '/');
    return s && s[1] ? s + 1 : p;
}

/* ---- 2 UTF-8 ---------------------------------------------------------- */

#define BAD 0xDC00u /* BAD | byte marks a byte that is not valid UTF-8 */

static int dec(const char *str, int n, uint32_t *cp)
{
    const unsigned char *s = (const unsigned char *)str;
    uint32_t c = s[0];
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    int l = c >= 0xf0 && c < 0xf5 ? 4 : c >= 0xe0 && c < 0xf0 ? 3 : c >= 0xc2 && c < 0xe0 ? 2 : 0;
    if (l && l <= n) {
        uint32_t v = c & (0x7fu >> l);
        int i = 1;
        for (; i < l && (s[i] & 0xc0) == 0x80; i++)
            v = v << 6 | (s[i] & 0x3fu);
        if (i == l && !(l == 3 && (v < 0x800 || (v >= 0xd800 && v < 0xe000))) &&
            !(l == 4 && (v < 0x10000 || v > 0x10ffff))) {
            *cp = v;
            return l;
        }
    }
    *cp = BAD | c;
    return 1;
}

static int enc(uint32_t c, char *o)
{
    if (c < 0x80) {
        o[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        o[0] = (char)(0xc0 | c >> 6);
        o[1] = (char)(0x80 | (c & 63));
        return 2;
    }
    if (c < 0x10000) {
        o[0] = (char)(0xe0 | c >> 12);
        o[1] = (char)(0x80 | (c >> 6 & 63));
        o[2] = (char)(0x80 | (c & 63));
        return 3;
    }
    o[0] = (char)(0xf0 | c >> 18);
    o[1] = (char)(0x80 | (c >> 12 & 63));
    o[2] = (char)(0x80 | (c >> 6 & 63));
    o[3] = (char)(0x80 | (c & 63));
    return 4;
}

static bool in_table(const uint32_t (*t)[2], int n, uint32_t c)
{
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (c < t[m][0])
            hi = m - 1;
        else if (c > t[m][1])
            lo = m + 1;
        else
            return true;
    }
    return false;
}

/* number of terminal cells, without depending on the locale */
static int cwidth(uint32_t c)
{
    static const uint32_t ZERO[][2] = {
        {0x300, 0x36f},   {0x483, 0x489},   {0x591, 0x5bd},   {0x5bf, 0x5bf},   {0x5c1, 0x5c2},
        {0x5c4, 0x5c5},   {0x610, 0x61a},   {0x64b, 0x65f},   {0x670, 0x670},   {0x6d6, 0x6dc},
        {0x6df, 0x6e4},   {0x6e7, 0x6e8},   {0x6ea, 0x6ed},   {0x93c, 0x93c},   {0x941, 0x948},
        {0x94d, 0x94d},   {0xe31, 0xe31},   {0xe34, 0xe3a},   {0xe47, 0xe4e},   {0x1ab0, 0x1aff},
        {0x1dc0, 0x1dff}, {0x200b, 0x200f}, {0x202a, 0x202e}, {0x2060, 0x2064}, {0x20d0, 0x20ff},
        {0x302a, 0x302d}, {0x3099, 0x309a}, {0xfe00, 0xfe0f}, {0xfe20, 0xfe2f}, {0xfeff, 0xfeff},
        {0xe0100, 0xe01ef},
    };
    static const uint32_t WIDE[][2] = {
        {0x1100, 0x115f},   {0x231a, 0x231b},   {0x2329, 0x232a},   {0x23e9, 0x23ec},
        {0x23f0, 0x23f0},   {0x23f3, 0x23f3},   {0x25fd, 0x25fe},   {0x2614, 0x2615},
        {0x2648, 0x2653},   {0x267f, 0x267f},   {0x2693, 0x2693},   {0x26a1, 0x26a1},
        {0x26aa, 0x26ab},   {0x26bd, 0x26be},   {0x26c4, 0x26c5},   {0x26ce, 0x26ce},
        {0x26d4, 0x26d4},   {0x26ea, 0x26ea},   {0x26f2, 0x26f3},   {0x26f5, 0x26f5},
        {0x26fa, 0x26fa},   {0x26fd, 0x26fd},   {0x2705, 0x2705},   {0x270a, 0x270b},
        {0x2728, 0x2728},   {0x274c, 0x274c},   {0x274e, 0x274e},   {0x2753, 0x2755},
        {0x2757, 0x2757},   {0x2795, 0x2797},   {0x27b0, 0x27b0},   {0x27bf, 0x27bf},
        {0x2b1b, 0x2b1c},   {0x2b50, 0x2b50},   {0x2b55, 0x2b55},   {0x2e80, 0x3029},
        {0x302e, 0x303e},   {0x3041, 0x3098},   {0x309b, 0xa4cf},   {0xa960, 0xa97f},
        {0xac00, 0xd7a3},   {0xf900, 0xfaff},   {0xfe30, 0xfe6f},   {0xff00, 0xff60},
        {0xffe0, 0xffe6},   {0x16fe0, 0x18cff}, {0x1b000, 0x1b2ff}, {0x1f004, 0x1f004},
        {0x1f0cf, 0x1f0cf}, {0x1f18e, 0x1f18e}, {0x1f191, 0x1f19a}, {0x1f200, 0x1f320},
        {0x1f32d, 0x1f335}, {0x1f337, 0x1f37c}, {0x1f37e, 0x1f393}, {0x1f3a0, 0x1f3ca},
        {0x1f3cf, 0x1f3d3}, {0x1f3e0, 0x1f3f0}, {0x1f3f4, 0x1f3f4}, {0x1f3f8, 0x1f43e},
        {0x1f440, 0x1f440}, {0x1f442, 0x1f4fc}, {0x1f4ff, 0x1f53d}, {0x1f54b, 0x1f54e},
        {0x1f550, 0x1f567}, {0x1f57a, 0x1f57a}, {0x1f595, 0x1f596}, {0x1f5a4, 0x1f5a4},
        {0x1f5fb, 0x1f64f}, {0x1f680, 0x1f6c5}, {0x1f6cc, 0x1f6cc}, {0x1f6d0, 0x1f6d2},
        {0x1f6d5, 0x1f6d7}, {0x1f6dc, 0x1f6df}, {0x1f6eb, 0x1f6ec}, {0x1f6f4, 0x1f6fc},
        {0x1f7e0, 0x1f7eb}, {0x1f7f0, 0x1f7f0}, {0x1f90c, 0x1f93a}, {0x1f93c, 0x1f945},
        {0x1f947, 0x1f9ff}, {0x1fa70, 0x1faff}, {0x20000, 0x3fffd},
    };
    if (c < 0x300)
        return 1;
    if (in_table(ZERO, LEN(ZERO), c))
        return 0;
    return c >= 0x1100 && in_table(WIDE, LEN(WIDE), c) ? 2 : 1;
}

static int next_char(const char *s, int n, int i)
{
    uint32_t c;
    if (i >= n)
        return n;
    i += dec(s + i, n - i, &c);
    while (i < n && (s[i] & 0x80)) { /* keep combining marks with their base */
        int l = dec(s + i, n - i, &c);
        if (cwidth(c))
            break;
        i += l;
    }
    return i;
}

static int prev_char(const char *s, int i)
{
    while (i > 0) {
        uint32_t c;
        int j = i - 1;
        while (j > 0 && i - j < 4 && (s[j] & 0xc0) == 0x80)
            j--;
        if (dec(s + j, i - j, &c) != i - j) {
            j = i - 1;
            c = BAD;
        }
        i = j;
        if (cwidth(c))
            break;
    }
    return i;
}

static bool is_word(char c) { return isalnum((unsigned char)c) || c == '_' || (c & 0x80); }

/* ---- 3 text buffer ----------------------------------------------------
 * The file is read into one block and every line points into it.  A line
 * gets memory of its own when it is first changed.  The line table is a
 * gap buffer, so adding lines in one place does not move the whole table. */

#define LINE_MAX_LEN ((1u << 28) - 64)

typedef struct {
    char    *s;
    uint32_t len;
    uint32_t cap : 28; /* 0: s points into the file block */
    uint32_t st : 4;   /* syntax state at the end of the line */
} Line;

typedef struct {
    int y, x; /* line and byte offset */
} Pos;

typedef struct {
    char  *s;
    size_t len, cap;
    Pos    p;      /* where the text starts */
    Pos    before; /* cursor before the change */
    uint32_t grp;
    bool   ins;
} Op;

typedef struct Lang Lang;

/* a difference: lines a to a + an of the old text are lines b to b + bn of the new one */
typedef struct {
    int a, an, b, bn;
} Hunk;

typedef struct {
    char *path; /* NULL: untitled */
    char *blob;
    Line *a;
    int   n, gs, gl, cap; /* lines, gap start, gap length, table size */
    Pos   c, an;          /* cursor, selection anchor */
    bool  sel, mark;
    bool  col;    /* the selection is a block between two columns, see "columns" */
    int   ca, cc; /* the columns of its corners: of an and of c */
    int   want; /* column that up and down try to keep, -1: none */
    int   top, topx, left; /* first visible line, and the byte its first visible row starts at */
    bool  follow; /* scroll to the cursor */
    bool  crlf, latin1, readonly, meta_dirty, spaces;
    int   step; /* indentation step when using spaces */
    const Lang *lang;
    int   hlv, hld, hlmax; /* validity of the syntax states, see hl_note() */
    /* comparison with the file on the disk, see base_touch() */
    int   base;       /* BASE_NONE, BASE_SAME or BASE_LINES */
    uint64_t *bline;  /* hashes of the lines of the file */
    int   nbline, pre, suf; /* lines that are surely the same at the start and at the end */
    Hunk *hunk;
    int   nhunk;
    uint32_t hunk_changes; /* value of `changes` when the hunks were made */
    bool  hunk_slow;
    int  *bm; /* bookmarks: lines in order */
    int   nbm, bmcap;
    uint32_t inner; /* counts the changes that are not just new text at the end */
    uint32_t play_grp; /* the last step of undo before a macro */
    Op   *op;
    int   nop, opcap, upos, saved;
    size_t opbytes;
    uint32_t grp;
    int   gdepth, joinkind;
    bool  exists;
    dev_t dev;
    ino_t ino;
    off_t size;
    struct timespec mtime;
    /* watching the file */
    bool  tail;          /* show what is added to the file, like tail -f */
    bool  seen_set, told; /* a change on the disk was noticed, and reported */
    off_t seen_size;
    struct timespec seen;
    /* automatic backup */
    char *abs;        /* absolute path */
    int   id;
    uint32_t changes, bak_changes;
    int64_t bak_due;
    int   bak_wait;   /* ms between backups */
    char  bak[200];   /* name of the backup, "" if there is none */
} Buf;

/* What one window shows.  The state of the active window is in its Buf; the
 * other half of a split screen is kept here. */
typedef struct {
    Pos  c, an;
    bool sel, mark, follow, col;
    int  ca, cc, want, top, topx, left;
} View;

static bool split;
static int  active;     /* 0 upper window, 1 lower */
static View other;      /* the window that is not active */
static Buf *other_buf;  /* its file */

static View view_get(const Buf *b)
{
    return (View){b->c, b->an, b->sel, b->mark, b->follow, b->col, b->ca, b->cc, b->want, b->top, b->topx, b->left};
}

static void view_set(Buf *b, View v)
{
    b->c = v.c, b->an = v.an;
    b->sel = v.sel, b->mark = v.mark, b->follow = v.follow;
    b->col = v.col, b->ca = v.ca, b->cc = v.cc;
    b->want = v.want, b->top = v.top, b->topx = v.topx, b->left = v.left;
}

static int pos_cmp(Pos a, Pos b) { return a.y != b.y ? (a.y < b.y ? -1 : 1) : (a.x > b.x) - (a.x < b.x); }

static Line *ln(const Buf *b, int i) { return &b->a[i < b->gs ? i : i + b->gl]; }

static void lines_gap(Buf *b, int at, int need)
{
    if (b->gl < need) {
        if (b->n > INT_MAX / 2 - need - 1024)
            die("too many lines");
        int grow = need + b->n / 8 + 64, tail = b->n - b->gs;
        b->a = xrealloc(b->a, (size_t)(b->n + b->gl + grow) * sizeof *b->a);
        memmove(b->a + b->gs + b->gl + grow, b->a + b->gs + b->gl, (size_t)tail * sizeof *b->a);
        b->gl += grow;
        b->cap = b->n + b->gl;
    }
    if (at < b->gs)
        memmove(b->a + at + b->gl, b->a + at, (size_t)(b->gs - at) * sizeof *b->a);
    else if (at > b->gs)
        memmove(b->a + b->gs, b->a + b->gs + b->gl, (size_t)(at - b->gs) * sizeof *b->a);
    b->gs = at;
}

static void lines_insert(Buf *b, int at, int k)
{
    lines_gap(b, at, k);
    memset(b->a + at, 0, (size_t)k * sizeof *b->a);
    b->gs += k;
    b->gl -= k;
    b->n += k;
}

static void lines_remove(Buf *b, int at, int k)
{
    lines_gap(b, at, 0);
    for (int i = 0; i < k; i++) {
        Line *l = &b->a[b->gs + b->gl + i];
        if (l->cap)
            free(l->s);
    }
    b->gl += k;
    b->n -= k;
}

static void line_room(Line *l, size_t need)
{
    if (need < l->len) /* the present text is kept even if the line gets shorter */
        need = l->len;
    if (need > LINE_MAX_LEN)
        die("a line is too long");
    if (l->cap >= need && l->cap)
        return;
    size_t cap = need + need / 2 + 16;
    if (cap > LINE_MAX_LEN)
        cap = LINE_MAX_LEN;
    char *s = l->cap ? xrealloc(l->s, cap) : xmalloc(cap);
    if (!l->cap && l->len)
        memcpy(s, l->s, l->len);
    l->s = s;
    l->cap = (uint32_t)cap & 0xfffffffu;
}

static void line_set(Line *l, const char *s, size_t n, const char *t, size_t m)
{
    line_room(l, n + m);
    if (n)
        memcpy(l->s, s, n);
    if (m)
        memcpy(l->s + n, t, m);
    l->len = (uint32_t)(n + m);
}

/* Notes for the syntax colours that lines p.y to e.y were inserted or removed.
 * hlv: the states of the lines before it are valid.  hld: the changed lines
 * are before it.  hlmax: the states from hld to hlmax fit each other, so they
 * are valid again as soon as one of them is recomputed and stays the same. */
static void hl_note(Buf *b, int y, int ey, bool ins)
{
    int k = ey - y;
    /* a recomputation that is not finished: line hlv may not fit hlv - 1 */
    b->hld = b->hlv < b->hlmax ? imax(b->hld, b->hlv) : 0;
    if (ins) {
        b->hlmax += b->hlmax > y ? k : 0;
        b->hld = imax(b->hld > y ? b->hld + k : 0, ey + 1);
    } else {
        b->hlmax = b->hlmax > ey ? b->hlmax - k : imin(b->hlmax, y);
        b->hld = imax(b->hld > ey ? b->hld - k : 0, y + 1);
    }
    b->hlv = imin(b->hlv, y);
}

static void hl_reset(Buf *b) { b->hlv = b->hld = b->hlmax = 0; }

static Pos insert_lines(Buf *b, Pos p, const char *s, size_t n)
{
    Line *l = ln(b, p.y);
    const char *nl = n ? memchr(s, '\n', n) : NULL;
    if (!nl) {
        line_room(l, (size_t)l->len + n);
        memmove(l->s + p.x + n, l->s + p.x, l->len - (size_t)p.x);
        if (n)
            memcpy(l->s + p.x, s, n);
        l->len += (uint32_t)n;
        return (Pos){p.y, p.x + (int)n};
    }
    int k = 0;
    for (const char *q = nl; q; q = memchr(q + 1, '\n', n - (size_t)(q + 1 - s)))
        k++;
    lines_insert(b, p.y + 1, k);
    l = ln(b, p.y);
    const char *q = s + n;
    while (q[-1] != '\n')
        q--;
    size_t lastn = (size_t)(s + n - q);
    line_set(ln(b, p.y + k), q, lastn, l->s + p.x, l->len - (size_t)p.x);
    size_t first = (size_t)(nl - s);
    line_room(l, (size_t)p.x + first);
    memcpy(l->s + p.x, s, first);
    l->len = (uint32_t)((size_t)p.x + first);
    const char *at = nl + 1;
    for (int i = 1; i < k; i++) {
        const char *e = memchr(at, '\n', n - (size_t)(at - s));
        line_set(ln(b, p.y + i), at, (size_t)(e - at), NULL, 0);
        at = e + 1;
    }
    return (Pos){p.y + k, (int)lastn};
}

static void delete_lines(Buf *b, Pos p, Pos e)
{
    Line *l = ln(b, p.y);
    if (p.y == e.y) {
        line_room(l, l->len);
        memmove(l->s + p.x, l->s + e.x, l->len - (size_t)e.x);
        l->len -= (uint32_t)(e.x - p.x);
        return;
    }
    Line *m = ln(b, e.y);
    size_t tail = m->len - (size_t)e.x;
    line_room(l, (size_t)p.x + tail);
    if (tail)
        memcpy(l->s + p.x, m->s + e.x, tail);
    l->len = (uint32_t)((size_t)p.x + tail);
    lines_remove(b, p.y + 1, e.y - p.y);
}

/* Where a position goes when text is inserted from p to e, or deleted. */
static void shift_insert(Pos *q, Pos p, Pos e)
{
    if (q->y == p.y && q->x > p.x)
        *q = (Pos){e.y, e.x + q->x - p.x};
    else if (q->y > p.y)
        q->y += e.y - p.y;
}

static void shift_delete(Pos *q, Pos p, Pos e)
{
    if (pos_cmp(*q, p) <= 0)
        return;
    if (pos_cmp(*q, e) < 0)
        *q = p;
    else if (q->y == e.y)
        *q = (Pos){p.y, p.x + q->x - e.x};
    else
        q->y -= e.y - p.y;
}

static void shift_view(View *v, void (*f)(Pos *, Pos, Pos), Pos p, Pos e)
{
    Pos t = {v->top, v->topx};
    f(&v->c, p, e);
    f(&v->an, p, e);
    f(&t, p, e);
    v->top = t.y;
    v->topx = t.x;
}

/* Which lines have changed since the file was read or saved?  The hashes of its
 * lines are stored just before the first change.  `pre` and `suf` limit the
 * part that has to be compared, so that it is small even if the file is not. */
enum { BASE_NONE, BASE_SAME, BASE_LINES };

static uint64_t hash_line(const Line *l)
{
    uint64_t h = l->len + 1, v;
    size_t n = l->len, i = 0;
    for (; i + 8 <= n; i += 8) {
        memcpy(&v, l->s + i, 8);
        h = (h ^ v) * 0x9e3779b97f4a7c15u;
        h ^= h >> 32;
    }
    if (i < n) {
        v = 0;
        memcpy(&v, l->s + i, n - i);
        h = (h ^ v) * 0x9e3779b97f4a7c15u;
        h ^= h >> 32;
    }
    return h;
}

static uint64_t *hash_lines(const Buf *b, int from, int to)
{
    uint64_t *h = xmalloc((size_t)imax(to - from, 1) * sizeof *h);
    for (int i = from; i < to; i++)
        h[i - from] = hash_line(ln(b, i));
    return h;
}

static void base_set(Buf *b, int state)
{
    free(b->bline);
    free(b->hunk);
    b->bline = NULL;
    b->hunk = NULL;
    b->nhunk = 0;
    b->hunk_slow = false;
    b->hunk_changes = b->changes;
    b->base = state;
}

static void base_touch(Buf *b)
{
    if (b->base != BASE_SAME)
        return;
    b->bline = hash_lines(b, 0, b->n);
    b->nbline = b->pre = b->suf = b->n;
    b->base = BASE_LINES;
}

static void base_changed(Buf *b, int y, int ey)
{
    b->pre = imin(b->pre, y);
    b->suf = imin(b->suf, b->n - 1 - ey);
}

#define DIFF_MAX 1000 /* more differences than this are found in a simpler way */

static void hunk_add(Hunk **h, int *n, Hunk x)
{
    if (!(*n & (*n - 1)))
        *h = xrealloc(*h, (size_t)(*n ? *n * 2 : 1) * sizeof **h);
    (*h)[(*n)++] = x;
}

/* The difference of two texts, by the algorithm of Eugene W. Myers. */
static Hunk *diff(const uint64_t *a, int an, const uint64_t *b, int bn, int *count)
{
    Hunk *h = NULL;
    int nh = 0, pre = 0, *v = NULL, d, x = 0;
    while (pre < an && pre < bn && a[pre] == b[pre])
        pre++;
    while (an > pre && bn > pre && a[an - 1] == b[bn - 1])
        an--, bn--;
    a += pre, b += pre;
    an -= pre, bn -= pre;
    *count = 0;
    if (!an || !bn) {
        if (an || bn)
            hunk_add(&h, &nh, (Hunk){pre, an, pre, bn});
        *count = nh;
        return h;
    }
    /* step d of diagonal k is at v[d * d + d + k] */
    for (d = 0; d <= DIFF_MAX; d++) {
        if (!(d & (d - 1)) || !d)
            v = xrealloc(v, (size_t)(d ? 2 * d : 1) * (size_t)(d ? 2 * d : 1) * sizeof *v);
        int *now = v + d * d + d, *old = d ? v + (d - 1) * (d - 1) + d - 1 : NULL, k;
        for (k = -d; k <= d; k += 2) {
            x = !d ? 0 : k == -d || (k != d && old[k - 1] < old[k + 1]) ? old[k + 1] : old[k - 1] + 1;
            while (x < an && x - k < bn && a[x] == b[x - k])
                x++;
            now[k] = x;
            if (k == an - bn && x >= an)
                break;
        }
        if (k <= d)
            break;
    }
    if (d > DIFF_MAX) {
        free(v);
        if (an != bn) {
            hunk_add(&h, &nh, (Hunk){pre, an, pre, bn});
        } else {
            for (int i = 0, j; i < an; i = j + 1) {
                for (j = i; j < an && a[j] != b[j]; j++)
                    ;
                if (j > i)
                    hunk_add(&h, &nh, (Hunk){pre + i, j - i, pre + i, j - i});
            }
        }
        *count = nh;
        return h;
    }
    x = an;
    for (int y = bn; d > 0; d--) { /* back along the path */
        int k = x - y, *old = v + (d - 1) * (d - 1) + d - 1;
        bool ins = k == -d || (k != d && old[k - 1] < old[k + 1]);
        int px = ins ? old[k + 1] : old[k - 1], py = px - (ins ? k + 1 : k - 1);
        Hunk *l = nh ? &h[nh - 1] : NULL;
        if (l && l->a == pre + px + !ins && l->b == pre + py + ins)
            *l = (Hunk){pre + px, l->an + !ins, pre + py, l->bn + ins};
        else
            hunk_add(&h, &nh, (Hunk){pre + px, !ins, pre + py, ins});
        x = px, y = py;
    }
    free(v);
    for (int i = 0; i < nh / 2; i++) {
        Hunk t = h[i];
        h[i] = h[nh - 1 - i];
        h[nh - 1 - i] = t;
    }
    *count = nh;
    return h;
}

static int64_t now_ms(void);

/* Brings the hunks up to date.  If it takes long, it is done when there is a
 * pause in the typing. */
static void hunks_update(Buf *b, bool force)
{
    if (b->base != BASE_LINES || b->hunk_changes == b->changes || (b->hunk_slow && !force))
        return;
    int64_t t = now_ms();
    int pre = b->pre;
    uint64_t *h = hash_lines(b, pre, b->n - b->suf);
    free(b->hunk);
    b->hunk = diff(b->bline + pre, b->nbline - b->suf - pre, h, b->n - b->suf - pre, &b->nhunk);
    free(h);
    for (int i = 0; i < b->nhunk; i++) {
        b->hunk[i].a += pre;
        b->hunk[i].b += pre;
    }
    b->hunk_changes = b->changes;
    b->hunk_slow = now_ms() - t > 10;
}

/* '+' added, '~' changed, '-' lines were deleted before this one, 0 the same */
static int line_mark(const Buf *b, int y)
{
    int lo = 0, hi = b->nhunk;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (b->hunk[m].b <= y)
            lo = m + 1;
        else
            hi = m;
    }
    const Hunk *h = lo ? &b->hunk[lo - 1] : NULL;
    if (h && y < h->b + h->bn)
        return y < h->b + h->an ? '~' : '+';
    if (h && !h->bn && y == h->b)
        return '-';
    return y == b->n - 1 && lo < b->nhunk ? '-' : 0; /* the end of the file was deleted */
}

/* Bookmarks move with their lines. */
#define MAX_MARKS 1000

static int mark_find(const Buf *b, int y) /* the first one at y or after it */
{
    int i = 0;
    while (i < b->nbm && b->bm[i] < y)
        i++;
    return i;
}

static bool mark_at(const Buf *b, int y)
{
    int i = mark_find(b, y);
    return i < b->nbm && b->bm[i] == y;
}

static bool mark_set(Buf *b, int y, bool on)
{
    int i = mark_find(b, y);
    bool is = i < b->nbm && b->bm[i] == y;
    if (on == is)
        return true;
    if (!on) {
        memmove(b->bm + i, b->bm + i + 1, (size_t)(b->nbm - i - 1) * sizeof *b->bm);
        b->nbm--;
        return true;
    }
    if (b->nbm == MAX_MARKS)
        return false;
    if (b->nbm == b->bmcap)
        b->bm = xrealloc(b->bm, (size_t)(b->bmcap = b->bmcap * 2 + 16) * sizeof *b->bm);
    memmove(b->bm + i + 1, b->bm + i, (size_t)(b->nbm - i) * sizeof *b->bm);
    b->bm[i] = y;
    b->nbm++;
    return true;
}

static void marks_insert(Buf *b, Pos p, Pos e)
{
    for (int i = mark_find(b, p.y); i < b->nbm; i++)
        if (b->bm[i] > p.y || (!p.x && !e.x)) /* whole lines were put above it */
            b->bm[i] += e.y - p.y;
}

/* `tail`: something is left of line e.y */
static void marks_delete(Buf *b, Pos p, Pos e, bool tail)
{
    int n = mark_find(b, p.y);
    if (p.y == e.y)
        return;
    for (int i = n; i < b->nbm; i++) {
        int y = b->bm[i];
        if (y == p.y ? !p.x && !e.x : y < e.y || (y == e.y && p.x && !tail))
            continue; /* the line is gone */
        y -= y > p.y ? e.y - p.y : 0;
        if (!n || b->bm[n - 1] != y)
            b->bm[n++] = y;
    }
    b->nbm = n;
}

static Pos raw_insert(Buf *b, Pos p, const char *s, size_t n)
{
    base_touch(b);
    b->inner += p.y < b->n - 1;
    Pos e = insert_lines(b, p, s, n);
    marks_insert(b, p, e);
    base_changed(b, p.y, e.y);
    hl_note(b, p.y, e.y, true);
    b->changes++;
    if (split && other_buf == b)
        shift_view(&other, shift_insert, p, e);
    return e;
}

static void raw_delete(Buf *b, Pos p, Pos e)
{
    base_touch(b);
    b->inner++;
    marks_delete(b, p, e, e.x < (int)ln(b, e.y)->len);
    delete_lines(b, p, e);
    base_changed(b, p.y, p.y);
    hl_note(b, p.y, e.y, false);
    b->changes++;
    if (split && other_buf == b)
        shift_view(&other, shift_delete, p, e);
}

static char *get_range(const Buf *b, Pos p, Pos e, size_t *len)
{
    size_t n = 0;
    for (int y = p.y; y <= e.y; y++)
        n += (size_t)((y == e.y ? e.x : (int)ln(b, y)->len) - (y == p.y ? p.x : 0)) + (y < e.y);
    char *s = xmalloc(n + 1), *o = s;
    for (int y = p.y; y <= e.y; y++) {
        const Line *l = ln(b, y);
        int from = y == p.y ? p.x : 0, to = y == e.y ? e.x : (int)l->len;
        if (to > from)
            memcpy(o, l->s + from, (size_t)(to - from));
        o += to - from;
        if (y < e.y)
            *o++ = '\n';
    }
    *o = 0;
    *len = n;
    return s;
}

/* ---- 4 undo ----------------------------------------------------------- */

#define UNDO_BYTES ((size_t)256 << 20)
enum { JOIN_NONE, JOIN_TYPE, JOIN_BACK, JOIN_DEL, JOIN_COLUMN };

static bool is_dirty(const Buf *b) { return b->upos != b->saved || b->meta_dirty; }

static void group_begin(Buf *b)
{
    if (b->gdepth++ == 0)
        b->grp++;
}

static void group_end(Buf *b)
{
    b->gdepth--;
    b->joinkind = JOIN_NONE;
}

static void undo_trim(Buf *b) /* forget the oldest changes */
{
    int k = b->nop / 4;
    while (k < b->nop && k > 0 && b->op[k].grp == b->op[k - 1].grp)
        k++;
    if (k <= 0 || k >= b->nop)
        return;
    for (int i = 0; i < k; i++) {
        b->opbytes -= b->op[i].cap;
        free(b->op[i].s);
    }
    memmove(b->op, b->op + k, (size_t)(b->nop - k) * sizeof *b->op);
    b->nop -= k;
    b->upos -= k;
    b->saved = b->saved >= k ? b->saved - k : -1;
}

/* takes ownership of s */
static void undo_push(Buf *b, bool ins, Pos p, char *s, size_t n)
{
    if (b->saved > b->upos)
        b->saved = -1;
    while (b->nop > b->upos) {
        b->nop--;
        b->opbytes -= b->op[b->nop].cap;
        free(b->op[b->nop].s);
    }
    if (b->opbytes + n > UNDO_BYTES && b->gdepth == 0)
        undo_trim(b);
    if (b->nop == b->opcap) {
        b->opcap = b->opcap * 2 + 64;
        b->op = xrealloc(b->op, (size_t)b->opcap * sizeof *b->op);
    }
    if (b->gdepth == 0)
        b->grp++;
    b->op[b->nop++] = (Op){s, n, n, p, b->c, b->grp, ins};
    b->opbytes += n;
    b->upos = b->nop;
}

static void op_room(Buf *b, Op *o, size_t n)
{
    if (o->len + n > o->cap) {
        b->opbytes -= o->cap;
        o->cap = (o->len + n) * 2 + 16;
        o->s = xrealloc(o->s, o->cap);
        b->opbytes += o->cap;
    }
}

/* Consecutive typing or deleting becomes one step of undo. */
static Op *joinable(Buf *b, int kind)
{
    if (kind == JOIN_NONE || b->joinkind != kind || b->gdepth || !b->nop || b->upos != b->nop)
        return NULL;
    return &b->op[b->nop - 1];
}

static Pos ed_insert(Buf *b, Pos p, const char *s, size_t n, int kind)
{
    if (!n)
        return p;
    b->tail = false; /* editing ends following */
    Op *o = joinable(b, kind);
    if (o && o->ins && o->p.y == p.y && o->p.x + (int)o->len == p.x && !memchr(s, '\n', n) &&
        !memchr(o->s, '\n', o->len) && !(o->s[o->len - 1] == ' ' && s[0] != ' ')) {
        op_room(b, o, n);
        memcpy(o->s + o->len, s, n);
        o->len += n;
    } else {
        undo_push(b, true, p, memcpy(xmalloc(n), s, n), n);
    }
    b->joinkind = kind;
    return raw_insert(b, p, s, n);
}

static void ed_delete(Buf *b, Pos p, Pos e, int kind)
{
    if (pos_cmp(p, e) >= 0)
        return;
    b->tail = false;
    size_t n;
    char *s = get_range(b, p, e, &n);
    Op *o = joinable(b, kind);
    if (o && !o->ins && kind == JOIN_BACK && pos_cmp(o->p, e) == 0) {
        op_room(b, o, n);
        memmove(o->s + n, o->s, o->len);
        memcpy(o->s, s, n);
        o->len += n;
        o->p = p;
        free(s);
    } else if (o && !o->ins && kind == JOIN_DEL && pos_cmp(o->p, p) == 0) {
        op_room(b, o, n);
        memcpy(o->s + o->len, s, n);
        o->len += n;
        free(s);
    } else {
        undo_push(b, false, p, s, n);
    }
    b->joinkind = kind;
    raw_delete(b, p, e);
}

static Pos text_end(Pos p, const char *s, size_t n)
{
    for (const char *e = s + n, *q; n && (q = memchr(s, '\n', (size_t)(e - s))); s = q + 1) {
        p.y++;
        p.x = 0;
        n = (size_t)(e - q - 1);
    }
    p.x += (int)n;
    return p;
}

static bool do_undo(Buf *b)
{
    if (!b->upos)
        return false;
    uint32_t g = b->op[b->upos - 1].grp;
    while (b->upos && b->op[b->upos - 1].grp == g) {
        Op *o = &b->op[--b->upos];
        if (o->ins)
            raw_delete(b, o->p, text_end(o->p, o->s, o->len));
        else
            raw_insert(b, o->p, o->s, o->len);
        b->c = o->before;
    }
    return true;
}

static bool do_redo(Buf *b)
{
    if (b->upos == b->nop)
        return false;
    uint32_t g = b->op[b->upos].grp;
    while (b->upos < b->nop && b->op[b->upos].grp == g) {
        Op *o = &b->op[b->upos++];
        if (o->ins) {
            b->c = raw_insert(b, o->p, o->s, o->len);
        } else {
            raw_delete(b, o->p, text_end(o->p, o->s, o->len));
            b->c = o->p;
        }
    }
    return true;
}

static void buf_free(Buf *b)
{
    if (!b)
        return;
    for (int i = 0; i < b->n; i++)
        if (ln(b, i)->cap)
            free(ln(b, i)->s);
    for (int i = 0; i < b->nop; i++)
        free(b->op[i].s);
    base_set(b, BASE_NONE);
    free(b->bm);
    free(b->op);
    free(b->a);
    free(b->blob);
    free(b->path);
    free(b->abs);
    free(b);
}

/* ---- 5 colours -------------------------------------------------------- */

enum {
    A_TEXT, A_SEL, A_BORDER, A_TITLE, A_BAR, A_THUMB, A_NUM, A_CTRL, A_MATCH, A_BRACKET, A_ADD, A_CHG, A_DEL,
    H_COMMENT, H_STRING, H_NUMBER, H_KEYWORD, H_KEY, H_PRE,
    A_MENU, A_MHOT, A_MSEL, A_MSELHOT, A_MOFF,
    A_DLG, A_DLGHOT, A_FIELD, A_FSEL, A_BTN, A_BTNF, A_LIST, A_LDIR, A_LSEL,
    A_STATUS, A_SHADOW, A_ERR,
    A_MADD, A_MCHG, A_MDEL, /* marks at the edge: A_ADD, A_CHG and A_DEL the other way round */
    A_COUNT
};

enum { CM_NONE, CM_16, CM_256, CM_TRUE };

enum {
    BLACK, BLUE, GREEN, CYAN, RED, MAGENTA, BROWN, LGRAY,
    DGRAY, LBLUE, LGREEN, LCYAN, LRED, LMAGENTA, YELLOW, WHITE,
    INK, PANEL, MIST, SMOKE, SKY, LEAF, SAND, ROSE, LILAC, SLATE  /* default theme */
};

static const struct {
    uint32_t rgb;
    uint8_t  x256, ansi;
} PAL[] = {
    /* the VGA palette of MS-DOS */
    {0x000000, 16, 0},   {0x0000aa, 19, 4},   {0x00aa00, 34, 2},   {0x00aaaa, 37, 6},
    {0xaa0000, 124, 1},  {0xaa00aa, 127, 5},  {0xaa5500, 130, 3},  {0xaaaaaa, 248, 7},
    {0x555555, 240, 8},  {0x5555ff, 63, 12},  {0x55ff55, 83, 10},  {0x55ffff, 87, 14},
    {0xff5555, 203, 9},  {0xff55ff, 207, 13}, {0xffff55, 227, 11}, {0xffffff, 231, 15},
    [INK] = {0x1c1c1c, 234, 0},    [PANEL] = {0x3a3a3a, 237, 4},  [MIST] = {0xd0d0d0, 252, 7},
    [SMOKE] = {0x808080, 244, 8},  [SKY] = {0x87afff, 111, 12},   [LEAF] = {0x87d787, 114, 10},
    [SAND] = {0xffd787, 222, 11},  [ROSE] = {0xff8787, 210, 9},   [LILAC] = {0xd7afff, 183, 13},
    [SLATE] = {0x005f87, 24, 6},
};

/* The two looks that are only in dcedit. The others come from dckit.h. */
static const uint8_t OWN[2][A_COUNT][2] = {
    { /* blue: MS-DOS Edit */
        [A_TEXT] = {LGRAY, BLUE},      [A_SEL] = {BLUE, LGRAY},       [A_BORDER] = {LGRAY, BLUE},
        [A_TITLE] = {BLUE, LGRAY},     [A_BAR] = {BLUE, LGRAY},       [A_THUMB] = {BLACK, LGRAY},
        [A_NUM] = {CYAN, BLUE},        [A_CTRL] = {LRED, BLUE},       [H_COMMENT] = {CYAN, BLUE},
        [H_STRING] = {LGREEN, BLUE},   [H_NUMBER] = {LMAGENTA, BLUE}, [H_KEYWORD] = {WHITE, BLUE},
        [H_KEY] = {YELLOW, BLUE},      [H_PRE] = {LCYAN, BLUE},       [A_MENU] = {BLACK, LGRAY},
        [A_MHOT] = {RED, LGRAY},       [A_MSEL] = {WHITE, BLACK},     [A_MSELHOT] = {YELLOW, BLACK},
        [A_MOFF] = {DGRAY, LGRAY},     [A_DLG] = {BLACK, LGRAY},      [A_DLGHOT] = {RED, LGRAY},
        [A_FIELD] = {WHITE, BLUE},     [A_FSEL] = {BLACK, CYAN},      [A_BTN] = {BLACK, LGRAY},
        [A_BTNF] = {WHITE, BLACK},     [A_LIST] = {BLACK, LGRAY},     [A_LDIR] = {BLUE, LGRAY},
        [A_LSEL] = {BLACK, CYAN},      [A_STATUS] = {BLACK, CYAN},    [A_SHADOW] = {DGRAY, BLACK},
        [A_ERR] = {WHITE, RED},        [A_MATCH] = {BLACK, YELLOW},   [A_BRACKET] = {BLACK, LGREEN},
        [A_ADD] = {LGREEN, BLUE},      [A_CHG] = {YELLOW, BLUE},      [A_DEL] = {LRED, BLUE},
    },
    { /* default */
        [A_TEXT] = {MIST, INK},        [A_SEL] = {WHITE, SLATE},      [A_BORDER] = {SMOKE, INK},
        [A_TITLE] = {WHITE, PANEL},    [A_BAR] = {SMOKE, INK},        [A_THUMB] = {MIST, INK},
        [A_NUM] = {SMOKE, INK},        [A_CTRL] = {ROSE, INK},        [H_COMMENT] = {SMOKE, INK},
        [H_STRING] = {LEAF, INK},      [H_NUMBER] = {SAND, INK},      [H_KEYWORD] = {SKY, INK},
        [H_KEY] = {LILAC, INK},        [H_PRE] = {ROSE, INK},         [A_MENU] = {MIST, PANEL},
        [A_MHOT] = {SAND, PANEL},      [A_MSEL] = {WHITE, SLATE},     [A_MSELHOT] = {SAND, SLATE},
        [A_MOFF] = {SMOKE, PANEL},     [A_DLG] = {MIST, PANEL},       [A_DLGHOT] = {SAND, PANEL},
        [A_FIELD] = {WHITE, INK},      [A_FSEL] = {WHITE, SLATE},     [A_BTN] = {MIST, PANEL},
        [A_BTNF] = {WHITE, SLATE},     [A_LIST] = {MIST, PANEL},      [A_LDIR] = {SKY, PANEL},
        [A_LSEL] = {WHITE, SLATE},     [A_STATUS] = {MIST, PANEL},    [A_SHADOW] = {DGRAY, BLACK},
        [A_ERR] = {WHITE, RED},        [A_MATCH] = {BLACK, SAND},     [A_BRACKET] = {BLACK, LEAF},
        [A_ADD] = {LEAF, INK},         [A_CHG] = {SAND, INK},         [A_DEL] = {ROSE, INK},
    },
};

/* The theme terminal, and all but the two above where there are only 16 colors:
 * text and background, -1 is that of the terminal. */
static const int8_t TERM16[A_COUNT][2] = {
    [A_TEXT] = {-1, -1},    [A_SEL] = {15, 4},      [A_BORDER] = {8, -1},  [A_TITLE] = {15, 4},
    [A_BAR] = {8, -1},      [A_THUMB] = {-1, -1},   [A_NUM] = {8, -1},     [A_CTRL] = {9, -1},
    [H_COMMENT] = {8, -1},  [H_STRING] = {2, -1},   [H_NUMBER] = {3, -1},  [H_KEYWORD] = {12, -1},
    [H_KEY] = {5, -1},      [H_PRE] = {6, -1},      [A_MENU] = {0, 7},     [A_MHOT] = {1, 7},
    [A_MSEL] = {15, 4},     [A_MSELHOT] = {11, 4},  [A_MOFF] = {8, 7},     [A_DLG] = {0, 7},
    [A_DLGHOT] = {1, 7},    [A_FIELD] = {-1, -1},   [A_FSEL] = {15, 4},    [A_BTN] = {0, 7},
    [A_BTNF] = {15, 4},     [A_LIST] = {0, 7},      [A_LDIR] = {4, 7},     [A_LSEL] = {15, 4},
    [A_STATUS] = {0, 7},    [A_SHADOW] = {8, 0},    [A_ERR] = {15, 1},     [A_MATCH] = {0, 3},
    [A_BRACKET] = {0, 2},   [A_ADD] = {2, -1},      [A_CHG] = {3, -1},     [A_DEL] = {1, -1},
};

/* The roles of dckit.h for the others. */
static const uint8_t ROLE[A_COUNT][2] = {
    [A_TEXT] = {DK_TEXT, DK_BG},        [A_SEL] = {DK_SEL_FG, DK_SEL_BG},   [A_BORDER] = {DK_DIM, DK_BG},
    [A_TITLE] = {DK_BRIGHT, DK_PANEL},  [A_BAR] = {DK_DIM, DK_BG},          [A_THUMB] = {DK_TEXT, DK_BG},
    [A_NUM] = {DK_DIM, DK_BG},          [A_CTRL] = {DK_BAD, DK_BG},         [H_COMMENT] = {DK_DIM, DK_BG},
    [H_STRING] = {DK_S2, DK_BG},        [H_NUMBER] = {DK_S5, DK_BG},        [H_KEYWORD] = {DK_S3, DK_BG},
    [H_KEY] = {DK_S4, DK_BG},           [H_PRE] = {DK_S6, DK_BG},           [A_MENU] = {DK_TEXT, DK_PANEL},
    [A_MHOT] = {DK_ACCENT, DK_PANEL},   [A_MSEL] = {DK_SEL_FG, DK_SEL_BG},  [A_MSELHOT] = {DK_SEL_FG, DK_SEL_BG},
    [A_MOFF] = {DK_DIM, DK_PANEL},      [A_DLG] = {DK_TEXT, DK_PANEL},      [A_DLGHOT] = {DK_ACCENT, DK_PANEL},
    [A_FIELD] = {DK_BRIGHT, DK_BG},     [A_FSEL] = {DK_SEL_FG, DK_SEL_BG},  [A_BTN] = {DK_TEXT, DK_PANEL},
    [A_BTNF] = {DK_SEL_FG, DK_SEL_BG},  [A_LIST] = {DK_TEXT, DK_PANEL},     [A_LDIR] = {DK_ACCENT, DK_PANEL},
    [A_LSEL] = {DK_SEL_FG, DK_SEL_BG},  [A_STATUS] = {DK_TEXT, DK_PANEL},   [A_SHADOW] = {DK_FAINT, DK_BG},
    [A_ERR] = {DK_BG, DK_BAD},          [A_MATCH] = {DK_BG, DK_WARN},       [A_BRACKET] = {DK_BG, DK_GOOD},
    [A_ADD] = {DK_GOOD, DK_BG},         [A_CHG] = {DK_WARN, DK_BG},         [A_DEL] = {DK_BAD, DK_BG},
};

static struct dk_config shared; /* settings of all dc programs */

/* Themes by number: first those of dckit.h, of which 0 is the default, and then
 * the blue of MS-DOS Edit. */
static int theme_count(void)
{
    return dk_theme_count() + 1;
}

static const char *theme_name(int i)
{
    return i < dk_theme_count() ? dk_theme_get(i)->name : "blue";
}

static int theme_find(const char *s)
{
    if (!strcmp(s, "blue"))
        return dk_theme_count();
    return strcmp(s, "dark") ? dk_theme_find(s) : 0; /* the old name of the default */
}

static struct {
    char own_theme[64]; /* that of the configuration file, if any */
    int  theme, tab;
    bool numbers, syntax, spaces, indent, wrap, marks, history, blanks, session;
    int  backup; /* seconds, 0: off */
} cfg = {.tab = 8, .syntax = true, .indent = true, .marks = true, .history = true, .backup = 30};

static int  color_mode = CM_256;
static bool ascii_only, use_mouse = true;
static char sgr[A_COUNT][48];

/* One color as SGR parameters. */
static void theme_sgr(char *o, size_t z, int i, bool bg, bool swap)
{
    const struct dk_theme *t = dk_theme_get(cfg.theme);
    if (t->kind == DK_TERMINAL || color_mode == CM_16) {
        int c = TERM16[i][bg != swap];
        if (c < 0 && swap && !bg)
            c = 0; /* on a mark, which is colored */
        if (c < 0)
            snprintf(o, z, "%d", bg ? 49 : 39);
        else
            snprintf(o, z, "%d", (bg ? 40 : 30) + c + (c > 7 ? 52 : 0));
        return;
    }
    int r = ROLE[i][bg != swap];
    uint32_t c = t->c[r];
    if (t->kind == DK_LIGHT && r >= DK_S1) /* made for charts: too pale for text */
        c = dk_mix(c, t->c[DK_BRIGHT], 0.4);
    if (i == A_SHADOW && bg)
        c = dk_mix(c, 0, 0.5);
    if (bg && r == DK_BG && i != A_SHADOW && !shared.background)
        snprintf(o, z, "49");
    else
        dk_sgr(o, z, c, bg, color_mode == CM_TRUE ? 24 : 8);
}

static void colors_init(void)
{
    bool own = cfg.theme == 0 || cfg.theme == dk_theme_count();
    for (int i = 0; i < A_COUNT; i++) {
        bool mark = i >= A_MADD && i <= A_MDEL;
        int k = mark ? A_ADD + i - A_MADD : i;
        const uint8_t *t = OWN[cfg.theme == 0][k];
        int f = t[mark], g = t[!mark];
        char *o = sgr[i];
        size_t z = sizeof sgr[i];
        if (!own && color_mode != CM_NONE) {
            char a[20], b[20];
            theme_sgr(a, sizeof a, k, false, mark);
            theme_sgr(b, sizeof b, k, true, mark);
            snprintf(o, z, "\x1b[%s;%sm", a, b);
            continue;
        }
        if (color_mode == CM_TRUE) {
            uint32_t a = PAL[f].rgb, b = PAL[g].rgb;
            snprintf(o, z, "\x1b[38;2;%u;%u;%u;48;2;%u;%u;%um", a >> 16, a >> 8 & 255, a & 255, b >> 16,
                     b >> 8 & 255, b & 255);
        } else if (color_mode == CM_256) {
            snprintf(o, z, "\x1b[38;5;%d;48;5;%dm", PAL[f].x256, PAL[g].x256);
        } else if (color_mode == CM_16) {
            int a = PAL[f].ansi, b = PAL[g].ansi & 7; /* bright backgrounds are not portable */
            if (a == b)
                a = b == 0 ? 8 : 0;
            snprintf(o, z, "\x1b[%d;%dm", a < 8 ? 30 + a : 82 + a, 40 + b);
        } else {
            const char *m = "0";
            switch (i) {
            case A_SEL: case A_TITLE: case A_MENU: case A_MOFF: case A_STATUS: case A_FSEL:
            case A_BTNF: case A_LSEL: case A_CTRL: case A_MADD: case A_MCHG: case A_MDEL: m = "0;7"; break;
            case A_MHOT: m = "0;4;7"; break;
            case A_DLGHOT: case A_FIELD: case A_MATCH: m = "0;4"; break;
            case A_MSEL: case H_KEYWORD: case A_LDIR: case A_ADD: case A_CHG: m = "0;1"; break;
            case A_MSELHOT: case A_BRACKET: m = "0;1;4"; break;
            case A_ERR: m = "0;1;7"; break;
            default: break;
            }
            snprintf(o, z, "\x1b[%sm", m);
        }
    }
}

/* ---- 6 screen --------------------------------------------------------- */

typedef struct {
    uint32_t ch, mark; /* character and one combining mark */
    uint16_t at, w;    /* colour; width 1, 2 or 0 for the second half of a wide one */
} Cell;

static int    W = 80, H = 24;
static Cell  *back, *front; /* wanted contents, contents of the terminal */
static Str    out;
static int    tty_in = 0, tty_out = 1;
static struct termios tio_saved;
static volatile sig_atomic_t tty_active, got_winch, got_hup;
static bool   term_linux, in_tmux, in_screen;
static int    curx = -1, cury; /* where the cursor should be, -1: hidden */
static struct {
    int top, bot, by;
} scroll_hint[2]; /* for screen_flush: rows that moved, one for each window */
static int    shown_x = -2, shown_y = -2, shown_shape = -1;
static bool   overwrite;

static const char LEAVE[] = "\x1b[?1002l\x1b[?1006l\x1b[?2004l\x1b[0m\x1b[r\x1b[?7h\x1b[?25h\x1b[?1049l";

static bool write_all(int fd, const char *s, size_t n)
{
    while (n) {
        ssize_t r = write(fd, s, n);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN) {
                struct pollfd p = {fd, POLLOUT, 0};
                if (poll(&p, 1, 10000) > 0)
                    continue;
            }
            return false;
        }
        s += r;
        n -= (size_t)r;
    }
    return true;
}

static void term_restore(void) /* async-signal-safe */
{
    if (!tty_active)
        return;
    tty_active = 0;
    if (!term_linux)
        write_all(tty_out, "\x1b[0 q", 5);
    write_all(tty_out, LEAVE, sizeof LEAVE - 1);
    tcsetattr(tty_in, TCSANOW, &tio_saved);
}

static void front_invalidate(void)
{
    for (int i = 0; i < W * H; i++)
        front[i] = (Cell){UINT32_MAX, 0, 0, 1};
}

static void screen_size(void)
{
    struct winsize ws;
    int w = 80, h = 24;
    if (ioctl(tty_out, TIOCGWINSZ, &ws) == 0 && ws.ws_col && ws.ws_row) {
        w = ws.ws_col;
        h = ws.ws_row;
    }
    W = clamp(w, 1, 2000);
    H = clamp(h, 1, 1000);
    back = xrealloc(back, (size_t)(W * H) * sizeof *back);
    front = xrealloc(front, (size_t)(W * H) * sizeof *front);
    front_invalidate();
    scroll_hint[0].by = scroll_hint[1].by = 0;
    str_puts(&out, "\x1b[0m\x1b[2J");
}

static void term_start(void)
{
    if (tcgetattr(tty_in, &tio_saved) != 0)
        die("cannot read the terminal settings");
    struct termios t = tio_saved;
    t.c_iflag &= (tcflag_t) ~(IXON | ICRNL | INLCR | IGNCR | ISTRIP | BRKINT);
    t.c_oflag &= (tcflag_t)~OPOST;
    t.c_lflag &= (tcflag_t) ~(ICANON | ECHO | IEXTEN | ISIG);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    tcsetattr(tty_in, TCSANOW, &t);
    tty_active = 1;
    shown_x = shown_y = -2;
    shown_shape = -1;
    /* alternate screen, no line wrap, normal cursor keys, bracketed paste */
    str_puts(&out, "\x1b[?1049h\x1b[?7l\x1b[?1l\x1b[?2004h");
    if (use_mouse)
        str_puts(&out, "\x1b[?1002h\x1b[?1006h");
    screen_size();
}

static void put(int x, int y, uint32_t c, int at)
{
    if (x < 0 || y < 0 || x >= W || y >= H)
        return;
    Cell *p = &back[y * W + x];
    if (p->w == 0 && x > 0 && p[-1].w == 2) /* do not leave half of a wide character */
        p[-1].ch = ' ', p[-1].w = 1;
    if (p->w == 2 && x + 1 < W)
        p[1].ch = ' ', p[1].w = 1;
    *p = (Cell){c, 0, (uint16_t)at, 1};
}

static void put_wide(int x, int y, uint32_t c, int at)
{
    if (x < 0 || x + 1 >= W || y < 0 || y >= H) {
        put(x, y, '>', at);
        return;
    }
    put(x, y, c, at);
    put(x + 1, y, ' ', at);
    back[y * W + x].w = 2;
    back[y * W + x + 1].w = 0;
}

static void fill(int x, int y, int w, int h, uint32_t c, int at)
{
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            put(i, j, c, at);
}

/* one character of text; returns its width */
static int put_char(int x, int y, uint32_t c, int at, int ctrl_at)
{
    int w = cwidth(c);
    if (c < 32 || c == 127) {
        put(x, y, c == 127 ? '?' : c + 64, ctrl_at);
        return 1;
    }
    if ((c >= 0x80 && c < 0xa0) || (c & ~0xffu) == BAD || (ascii_only && c > 126)) {
        put(x, y, '?', ctrl_at);
        if (w == 2)
            put(x + 1, y, ' ', at);
        return imax(w, 1);
    }
    if (w == 2)
        put_wide(x, y, c, at);
    else if (w == 1)
        put(x, y, c, at);
    return w;
}

static int put_str(int x, int y, const char *s, int at, int max)
{
    int n = (int)strlen(s), w = 0;
    for (int i = 0; i < n;) {
        uint32_t c;
        i += dec(s + i, n - i, &c);
        int cw = cwidth(c);
        if (w + cw > max)
            break;
        w += put_char(x + w, y, c, at, at);
    }
    return w;
}

static int str_width(const char *s)
{
    int n = (int)strlen(s), w = 0;
    for (int i = 0; i < n;) {
        uint32_t c;
        i += dec(s + i, n - i, &c);
        w += cwidth(c);
    }
    return w;
}

/* a name cut from the left to fit: "...end/of/path" */
static int put_path(int x, int y, const char *s, int at, int max)
{
    int w = str_width(s), n = (int)strlen(s), i = 0;
    if (w > max && max > 3) {
        while (w > max - 3 && i < n) {
            uint32_t c;
            i += dec(s + i, n - i, &c);
            w -= cwidth(c);
        }
        put_str(x, y, "...", at, 3);
        return 3 + put_str(x + 3, y, s + i, at, max - 3);
    }
    return put_str(x, y, s, at, max);
}

static void out_fmt(const char *f, int a, int b)
{
    char t[40];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
    snprintf(t, sizeof t, f, a, b);
#pragma GCC diagnostic pop
    str_puts(&out, t);
}

static bool cell_eq(const Cell *a, const Cell *b)
{
    return a->ch == b->ch && a->at == b->at && a->w == b->w && a->mark == b->mark;
}

/* Let the terminal scroll the text area itself: one short sequence instead of
 * sending every line again. */
static void screen_scroll(int k)
{
    int t = scroll_hint[k].top, e = scroll_hint[k].bot, d = scroll_hint[k].by, h = e - t + 1;
    scroll_hint[k].by = 0;
    if (!d || abs(d) > h / 2 || t < 0 || e >= H)
        return;
    str_puts(&out, "\x1b[0m");
    out_fmt("\x1b[%d;%dr", t + 1, e + 1);
    out_fmt("\x1b[%d;1H", (d > 0 ? e : t) + 1, 0);
    for (int i = 0; i < abs(d); i++)
        str_puts(&out, d > 0 ? "\n" : "\x1bM");
    str_puts(&out, "\x1b[r");
    size_t keep = (size_t)((h - abs(d)) * W) * sizeof *front;
    if (d > 0)
        memmove(front + t * W, front + (t + d) * W, keep);
    else
        memmove(front + (t - d) * W, front + t * W, keep);
    int from = d > 0 ? e - d + 1 : t;
    for (int i = from * W; i < (from + abs(d)) * W; i++)
        front[i] = (Cell){UINT32_MAX, 0, 0, 1};
}

static void screen_flush(void)
{
    size_t start = out.n;
    str_puts(&out, "\x1b[?25l");
    size_t head = out.n;
    screen_scroll(0);
    screen_scroll(1);
    int at = -1, px = -1, py = -1;
    for (int y = 0; y < H; y++) {
        Cell *b = back + y * W, *f = front + y * W;
        if (!memcmp(b, f, (size_t)W * sizeof *b))
            continue;
        bool whole = false; /* rows with wide characters are sent as a whole */
        for (int x = 0; x < W && !whole; x++)
            whole = b[x].w != 1 || f[x].w != 1;
        for (int x = 0; x < W; x++) {
            if (b[x].w == 0 || (!whole && cell_eq(&b[x], &f[x])))
                continue;
            if (py != y || px != x) {
                if (py == y && px >= 0 && x > px && x - px < 4 && !whole) {
                    /* sending the few cells between is shorter than moving */
                    bool same = true;
                    for (int i = px; i < x; i++)
                        same = same && b[i].at == at && b[i].ch < 127 && !b[i].mark;
                    if (same)
                        for (int i = px; i < x; i++)
                            str_add(&out, (char[]){(char)b[i].ch}, 1);
                    else
                        out_fmt("\x1b[%dC", x - px, 0);
                } else {
                    out_fmt("\x1b[%d;%dH", y + 1, x + 1);
                }
            }
            if (at != b[x].at) {
                at = b[x].at;
                str_puts(&out, sgr[at]);
            }
            char u[8];
            int l = enc(b[x].ch, u);
            str_add(&out, u, (size_t)l);
            if (b[x].mark) {
                l = enc(b[x].mark, u);
                str_add(&out, u, (size_t)l);
            }
            py = y;
            px = x + b[x].w;
            if (b[x].mark || b[x].w == 2) /* terminals disagree about widths */
                px = -1;
        }
        memcpy(f, b, (size_t)W * sizeof *b);
    }
    int shape = overwrite ? 3 : 0;
    bool moved = out.n != head;
    if (!moved)
        out.n = start;
    if (!term_linux && shape != shown_shape)
        out_fmt("\x1b[%d q", shape, 0);
    if (moved || curx != shown_x || cury != shown_y) {
        if (curx >= 0) {
            out_fmt("\x1b[%d;%dH", cury + 1, curx + 1);
            str_puts(&out, "\x1b[?25h");
        } else {
            str_puts(&out, "\x1b[?25l");
        }
    }
    shown_x = curx;
    shown_y = cury;
    shown_shape = shape;
    if (out.n && !write_all(tty_out, out.s, out.n))
        got_hup = 1;
    out.n = 0;
}

/* ---- 7 input ---------------------------------------------------------- */

enum {
    K_NONE = 0x200000, K_UP, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_PGUP, K_PGDN, K_INS, K_DEL,
    K_BTAB, K_ENTER, K_ESC, K_BS, K_MOUSE, K_PASTE, K_PASTE_END, K_RESIZE, K_TICK,
    K_F1, K_F2, K_F3, K_F4, K_F5, K_F6, K_F7, K_F8, K_F9, K_F10, K_F11, K_F12, K_F13
};
enum { SHIFT = 1, ALT = 2, CTRL = 4 };
enum { M_DOWN, M_DRAG, M_UP, M_WHEELUP, M_WHEELDOWN };
#define CT(c) ((c) & 31)

typedef struct {
    int key, mod;
    int m, mx, my, clicks; /* mouse */
} Ev;

static unsigned char ib[65536];
static int      ipos, iend;
static Str      paste; /* text of the last K_PASTE */
static sigset_t wait_mask;

static int tilde_key(int n)
{
    static const int K[] = {
        [1] = K_HOME, [2] = K_INS,  [3] = K_DEL,  [4] = K_END,  [5] = K_PGUP, [6] = K_PGDN, [7] = K_HOME,
        [8] = K_END,  [11] = K_F1,  [12] = K_F2,  [13] = K_F3,  [14] = K_F4,  [15] = K_F5,  [17] = K_F6,
        [18] = K_F7,  [19] = K_F8,  [20] = K_F9,  [21] = K_F10, [23] = K_F11, [24] = K_F12, [25] = K_F13,
    };
    if (n == 200)
        return K_PASTE;
    if (n == 201)
        return K_PASTE_END;
    return n > 0 && n < LEN(K) && K[n] ? K[n] : K_NONE;
}

static int letter_key(int c)
{
    switch (c) {
    case 'A': return K_UP;
    case 'B': return K_DOWN;
    case 'C': return K_RIGHT;
    case 'D': return K_LEFT;
    case 'H': return K_HOME;
    case 'F': return K_END;
    case 'Z': return K_BTAB;
    case 'P': return K_F1;
    case 'Q': return K_F2;
    case 'R': return K_F3;
    case 'S': return K_F4;
    case 'M': return K_ENTER;
    default: return K_NONE;
    }
}

static int decode_csi(const unsigned char *b, int n, bool flush, Ev *e)
{
    int i = 2, par[4] = {0}, np = 0;
    if (i < n && b[i] == '[') { /* Linux console F1-F5: ESC [ [ A */
        if (n < 4)
            return flush ? n : 0;
        e->key = b[3] >= 'A' && b[3] <= 'E' ? K_F1 + (b[3] - 'A') : K_NONE;
        return 4;
    }
    bool mouse = i < n && b[i] == '<';
    if (mouse)
        i++;
    for (; i < n && b[i] >= 0x30 && b[i] <= 0x3f; i++) {
        if (b[i] == ';')
            np = imin(np + 1, 3);
        else if (b[i] <= '9' && par[np] < 100000)
            par[np] = par[np] * 10 + (b[i] - '0');
    }
    if (i >= n)
        return flush || i > 64 ? i : 0;
    int f = b[i++];
    if (mouse) {
        if (f != 'M' && f != 'm')
            return i;
        int btn = par[0];
        e->mod = (btn & 4 ? SHIFT : 0) | (btn & 8 ? ALT : 0) | (btn & 16 ? CTRL : 0);
        e->mx = par[1] - 1;
        e->my = par[2] - 1;
        if (btn & 64)
            e->m = (btn & 3) == 0 ? M_WHEELUP : (btn & 3) == 1 ? M_WHEELDOWN : -1;
        else if ((btn & 3) != 0)
            return i; /* only the left button */
        else
            e->m = f == 'm' ? M_UP : btn & 32 ? M_DRAG : M_DOWN;
        if (e->m >= 0)
            e->key = K_MOUSE;
        return i;
    }
    if (np)
        e->mod = par[1] > 1 ? (par[1] - 1) & 7 : 0;
    if (f == '~') {
        e->key = tilde_key(par[0]);
    } else if (f == '$' || f == '^' || f == '@') { /* rxvt */
        e->key = tilde_key(par[0]);
        e->mod = f == '$' ? SHIFT : f == '^' ? CTRL : SHIFT | CTRL;
    } else if (f >= 'a' && f <= 'd') { /* rxvt: Shift and an arrow */
        e->key = letter_key(f - 32);
        e->mod = SHIFT;
    } else {
        while (f < 0x40 && i < n)
            f = b[i++];
        e->key = letter_key(f);
    }
    return i;
}

/* Returns the number of bytes used, 0 if more are needed. */
static int decode(const unsigned char *b, int n, bool flush, Ev *e)
{
    *e = (Ev){.key = K_NONE};
    int c = b[0];
    if (c == 27) {
        if (n == 1) {
            if (!flush)
                return 0;
            e->key = K_ESC;
            return 1;
        }
        if (b[1] == '[') {
            if (n == 2 && !flush)
                return 0;
            return n == 2 ? 2 : decode_csi(b, n, flush, e);
        }
        if (b[1] == 'O') {
            if (n == 2) {
                if (!flush)
                    return 0;
                e->key = 'o';
                e->mod = ALT;
                return 2;
            }
            e->key = letter_key(b[2]);
            if (b[2] == 'C' || b[2] == 'D') /* PuTTY: Ctrl and an arrow */
                e->mod = CTRL;
            if (b[2] >= 'a' && b[2] <= 'd') {
                e->key = letter_key(b[2] - 32);
                e->mod = CTRL;
            }
            return 3;
        }
        if (b[1] == 27) { /* PuTTY and others: Alt and an arrow is Esc and the arrow */
            if (n == 2 && !flush)
                return 0;
            int k = n > 2 && (b[2] == '[' || b[2] == 'O') ? decode(b + 1, n - 1, flush, e) : 1;
            if (!k)
                return 0;
            if (e->key == K_UP || e->key == K_DOWN) {
                e->mod = ALT;
                return k + 1;
            }
            *e = (Ev){.key = K_ESC};
            return 1;
        }
        if (b[1] == 127 || b[1] == 8) {
            e->key = K_BS;
            e->mod = ALT;
            return 2;
        }
        if (b[1] >= 32 && b[1] < 127) {
            e->key = tolower(b[1]);
            e->mod = ALT;
            return 2;
        }
        e->key = K_ESC;
        return 1;
    }
    if (c == '\r' || c == '\n') {
        e->key = K_ENTER;
        return 1;
    }
    if (c == 127 || c == 8) {
        e->key = K_BS;
        return 1;
    }
    if (c < 128) {
        e->key = c;
        return 1;
    }
    uint32_t cp;
    int l = dec((const char *)b, n, &cp);
    if ((cp & ~0xffu) == BAD) {
        int need = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc2 ? 2 : 1;
        if (n < need && !flush)
            return 0;
        return 1;
    }
    e->key = (int)cp;
    return l;
}

static void hangup(void) __attribute__((noreturn));

/* Waits for input: 1 data, 0 timeout, -1 signal. */
static int input_wait(int ms)
{
    if (got_hup)
        hangup();
    if (ipos) {
        memmove(ib, ib + ipos, (size_t)(iend - ipos));
        iend -= ipos;
        ipos = 0;
    }
    if (iend == (int)sizeof ib)
        return 1;
    struct pollfd p = {tty_in, POLLIN, 0};
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000};
    int r = ppoll(&p, 1, ms < 0 ? NULL : &ts, &wait_mask);
    if (got_hup)
        hangup();
    if (r < 0)
        return -1;
    if (r == 0)
        return 0;
    ssize_t k = read(tty_in, ib + iend, sizeof ib - (size_t)iend);
    if (k < 0 && (errno == EINTR || errno == EAGAIN))
        return -1;
    if (k <= 0)
        hangup();
    iend += (int)k;
    return 1;
}

static void read_paste(void)
{
    static const char END[] = "\x1b[201~";
    paste.n = 0;
    for (;;) {
        size_t from = paste.n > 5 ? paste.n - 5 : 0;
        int got = iend - ipos;
        str_add(&paste, (char *)ib + ipos, (size_t)got);
        ipos = iend;
        char *q = paste.n ? memmem(paste.s + from, paste.n - from, END, 6) : NULL;
        if (q) {
            ipos = iend - (int)(paste.s + paste.n - (q + 6)); /* keep what follows */
            paste.n = (size_t)(q - paste.s);
            return;
        }
        int r;
        while ((r = input_wait(3000)) < 0)
            ;
        if (r == 0)
            return;
    }
}

/* the macro: keys that were recorded */
static struct {
    Ev     e;
    char  *s; /* pasted text */
    size_t n;
} *macro;
static int  nmacro, macro_cap, macro_at, macro_mark; /* macro_mark: the keys before the present command */
static bool recording, playing, macro_many, macro_fail;

static void macro_cut(int n)
{
    while (nmacro > n)
        free(macro[--nmacro].s);
}

static void macro_add(const Ev *e)
{
    if (e->key == K_MOUSE || e->key == K_RESIZE || e->key == K_TICK)
        return;
    if (nmacro == macro_cap) {
        macro_cap = macro_cap * 2 + 64;
        macro = xrealloc(macro, (size_t)macro_cap * sizeof *macro);
    }
    macro[nmacro].e = *e;
    macro[nmacro].s = NULL;
    macro[nmacro].n = 0;
    if (e->key == K_PASTE && paste.n) {
        macro[nmacro].s = memcpy(xmalloc(paste.n), paste.s, paste.n);
        macro[nmacro].n = paste.n;
    }
    nmacro++;
}

static bool input_pending(void) { return ipos < iend || (playing && macro_at < nmacro); }

/* The last key is read again by the next get_event(). */
static void unread_key(void)
{
    if (playing) {
        macro_at--;
        return;
    }
    ipos--;
    if (recording)
        macro_cut(nmacro - 1);
}

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* work for quiet moments, see section 9 */
static bool in_editor; /* no menu or dialog is open */
static int  idle_wait(void);
static void backup_run(void);
static bool watch_files(void);

static void get_event(Ev *e)
{
    static int64_t last_ms;
    static int lx = -1, ly = -1, clicks;
    bool flush = false;
    if (playing && macro_at < nmacro) {
        *e = macro[macro_at].e;
        paste.n = 0;
        if (macro[macro_at].n)
            str_add(&paste, macro[macro_at].s, macro[macro_at].n);
        macro_at++;
        return;
    }
    for (;;) {
        if (got_winch) {
            got_winch = 0;
            screen_size();
            *e = (Ev){.key = K_RESIZE};
            return;
        }
        backup_run();
        if (input_pending()) {
            int n = decode(ib + ipos, iend - ipos, flush, e);
            flush = false;
            if (n) {
                ipos += n;
                if (e->key == K_PASTE)
                    read_paste();
                if (e->key == K_MOUSE && e->m == M_DOWN) {
                    int64_t t = now_ms();
                    clicks = t - last_ms < 400 && e->mx == lx && e->my == ly ? clicks % 3 + 1 : 1;
                    last_ms = t;
                    lx = e->mx;
                    ly = e->my;
                    e->clicks = clicks;
                }
                if (e->key == K_NONE || e->key == K_PASTE_END)
                    continue;
                if (recording)
                    macro_add(e);
                return;
            }
            flush = input_wait(100) == 0; /* a lone Esc, or the rest is on its way */
        } else if (input_wait(idle_wait()) == 0 && in_editor && watch_files()) {
            *e = (Ev){.key = K_TICK};
            return;
        }
    }
}

/* ---- 8 syntax colours ------------------------------------------------- */

enum {
    F_HASH = 1,   /* # starts a comment only at the start of a word */
    F_PRE = 2,    /* # starts a preprocessor line */
    F_KEYS = 4,   /* key: value or key = value */
    F_JSON = 8,   /* "key": value */
    F_TRIPLE = 16, /* """ strings over many lines */
    F_TICK = 32,  /* ` strings over many lines */
    F_DOLLAR = 64, /* $variables */
    F_XML = 128, F_MD = 256, F_DIFF = 512, F_ICASE = 1024, F_NOESC = 2048
};

struct Lang {
    const char *name, *files; /* ".ext" or a whole file name, or "!" and an interpreter */
    const char *lc, *lc2, *bo, *bc, *quotes;
    unsigned    flags;
    const char *words;
};

#define C_WORDS " if else for while do switch case default break continue return goto sizeof struct union enum " \
    "typedef static const extern inline void int char short long float double signed unsigned bool true false " \
    "class public private protected virtual new delete this template typename namespace using try catch throw " \
    "auto nullptr NULL override final import package interface extends implements null instanceof abstract " \
    "volatile register restrict operator friend constexpr string var foreach in is as async await get set "

static const Lang LANGS[] = {
    {"C", ".c .h .cc .cpp .cxx .hpp .hh .ino .java .cs .kt .swift .scala .glsl", "//", NULL, "/*", "*/", "\"'",
     F_PRE, C_WORDS},
    {"JavaScript", ".js .mjs .cjs .ts .jsx .tsx !node", "//", NULL, "/*", "*/", "\"'`", F_TICK,
     " if else for while do switch case default break continue return function var let const new delete this "
     "class extends super import export from as async await yield try catch finally throw typeof instanceof in "
     "of void null undefined true false static get set interface type enum implements readonly private public "},
    {"Go", ".go", "//", NULL, "/*", "*/", "\"'`", F_TICK,
     " break case chan const continue default defer else fallthrough for func go goto if import interface map "
     "package range return select struct switch type var nil true false iota string int int64 int32 uint byte "
     "rune bool error float64 any make len cap append "},
    {"Rust", ".rs", "//", NULL, "/*", "*/", "\"'", 0,
     " as async await break const continue crate dyn else enum extern false fn for if impl in let loop match "
     "mod move mut pub ref return self Self static struct super trait true type unsafe use where while i32 "
     "i64 u8 u32 u64 usize bool str String Option Result Some None Ok Err Vec Box "},
    {"PHP", ".php !php", "//", "#", "/*", "*/", "\"'", F_DOLLAR | F_HASH,
     " if else elseif for foreach while do switch case default break continue return function class new echo "
     "public private protected static const extends implements interface namespace use try catch throw null "
     "true false array isset empty require include require_once include_once as fn match "},
    {"Python", ".py .pyw !python", "#", NULL, NULL, NULL, "\"'", F_TRIPLE,
     " and as assert async await break class continue def del elif else except False finally for from global if "
     "import in is lambda None nonlocal not or pass raise return True try while with yield match case self "},
    {"Shell", ".sh .bash .zsh .ksh .bashrc .profile .bash_profile .bash_aliases .zshrc PKGBUILD !sh !bash !zsh "
              "!dash !ksh", "#", NULL, NULL, NULL, "\"'`", F_HASH | F_DOLLAR,
     " if then else elif fi for while until do done case esac in function return exit break continue local "
     "export readonly declare unset shift set source eval exec trap alias echo printf read test cd "},
    {"Perl", ".pl .pm !perl", "#", NULL, NULL, NULL, "\"'", F_HASH | F_DOLLAR,
     " if elsif else unless for foreach while until do sub my our local return use package require last next "
     "print die warn eval and or not eq ne lt gt "},
    {"Ruby", ".rb Gemfile Rakefile Vagrantfile !ruby", "#", NULL, NULL, NULL, "\"'", F_HASH,
     " if elsif else unless for while until do end def class module return yield begin rescue ensure raise nil "
     "true false self and or not in then case when require require_relative puts attr_accessor "},
    {"Lua", ".lua !lua", "--", NULL, "--[[", "]]", "\"'", 0,
     " and break do else elseif end false for function goto if in local nil not or repeat return then true "
     "until while "},
    {"SQL", ".sql", "--", NULL, "/*", "*/", "'\"", F_ICASE | F_NOESC,
     " select from where and or not null insert into values update set delete create table index view drop "
     "alter add column primary key foreign references join left right inner outer on group by order having "
     "limit offset union all distinct as in is like between exists case when then else end begin commit "
     "rollback transaction default unique int integer text varchar char boolean date timestamp numeric if "
     "grant revoke to function returns trigger asc desc count sum min max avg "},
    {"JSON", ".json .jsonc .webmanifest", "//", NULL, "/*", "*/", "\"", F_JSON, " true false null "},
    {"YAML", ".yml .yaml", "#", NULL, NULL, NULL, "\"'", F_HASH | F_KEYS, " true false null yes no on off "},
    {"Makefile", ".mk Makefile makefile GNUmakefile", "#", NULL, NULL, NULL, "\"'", F_HASH | F_DOLLAR | F_KEYS,
     " ifeq ifneq ifdef ifndef else endif include define endef export "},
    {"Dockerfile", ".dockerfile Dockerfile Containerfile", "#", NULL, NULL, NULL, "\"'", F_HASH | F_DOLLAR,
     " FROM AS RUN CMD LABEL EXPOSE ENV ADD COPY ENTRYPOINT VOLUME USER WORKDIR ARG ONBUILD STOPSIGNAL "
     "HEALTHCHECK SHELL "},
    {"CSS", ".css .scss .less", NULL, NULL, "/*", "*/", "\"'", F_KEYS, " important media import "},
    {"XML", ".html .htm .xml .svg .xhtml .vue .plist .xsl .csproj", NULL, NULL, "<!--", "-->", "\"'", F_XML, ""},
    {"Markdown", ".md .markdown", NULL, NULL, "<!--", "-->", "`", F_MD, ""},
    {"Diff", ".diff .patch", NULL, NULL, NULL, NULL, "", F_DIFF, ""},
    {"Config", ".conf .cfg .ini .toml .env .properties .service .socket .timer .mount .target .desktop .cnf .rules "
               ".repo .list .network .netdev .gitconfig .gitignore .dockerignore .editorconfig .inputrc .vimrc "
               "fstab hosts passwd group crontab sshd_config ssh_config sudoers exports resolv.conf .env.example "
               "config environment nginx.conf", "#", ";", NULL, NULL, "\"'", F_HASH | F_KEYS,
     " true false yes no on off "},
};

#define HL_MAX 20000 /* longer lines stay plain */
enum { ST_NONE, ST_COMMENT, ST_DQ3, ST_SQ3, ST_TICK };

static bool name_listed(const char *list, const char *name)
{
    size_t n = strlen(name);
    for (const char *p = list; n && (p = strstr(p, name)); p++)
        if ((p == list || p[-1] == ' ') && (p[n] == ' ' || !p[n]))
            return true;
    return false;
}

static const Lang *lang_find(const Buf *b)
{
    if (b->path) {
        const char *name = base_name(b->path), *ext = strrchr(name, '.');
        for (int i = 0; i < LEN(LANGS); i++)
            if (name_listed(LANGS[i].files, name) || (ext && name_listed(LANGS[i].files, ext)))
                return &LANGS[i];
    }
    const Line *l = ln(b, 0);
    if (l->len > 2 && l->s[0] == '#' && l->s[1] == '!') { /* #!/usr/bin/env python3 */
        char t[128], *word = NULL, *save = NULL;
        int n = imin((int)l->len - 2, (int)sizeof t - 1);
        memcpy(t, l->s + 2, (size_t)n);
        t[n] = 0;
        for (char *w = strtok_r(t, " \t", &save); w; w = strtok_r(NULL, " \t", &save)) {
            word = w;
            if (strcmp(base_name(w), "env") && w[0] != '-')
                break;
        }
        if (word) {
            char k[64];
            snprintf(k, sizeof k, "!%s", base_name(word));
            k[strcspn(k, "0123456789.")] = 0;
            for (int i = 0; i < LEN(LANGS); i++)
                if (name_listed(LANGS[i].files, k))
                    return &LANGS[i];
        }
    }
    if (l->len > 5 && !memcmp(l->s, "<?xml", 5))
        for (int i = 0; i < LEN(LANGS); i++)
            if (LANGS[i].flags & F_XML)
                return &LANGS[i];
    return NULL;
}

static bool starts(const char *s, int n, int i, const char *t)
{
    int k = t ? (int)strlen(t) : 0;
    return k && k <= n - i && !memcmp(s + i, t, (size_t)k);
}

static int find_str(const char *s, int n, int i, const char *t)
{
    const char *q = i < n ? memmem(s + i, (size_t)(n - i), t, strlen(t)) : NULL;
    return q ? (int)(q - s) : -1;
}

static void paint(uint8_t *at, int a, int b, int c)
{
    if (at && b > a)
        memset(at + a, c, (size_t)(b - a));
}

static bool is_keyword(const Lang *L, const char *s, int n)
{
    char t[40];
    if (n > 30)
        return false;
    t[0] = ' ';
    for (int i = 0; i < n; i++)
        t[i + 1] = (char)(L->flags & F_ICASE ? tolower((unsigned char)s[i]) : s[i]);
    t[n + 1] = ' ';
    t[n + 2] = 0;
    return strstr(L->words, t) != NULL;
}

/* Colours one line into at[] (if not NULL); returns the state at its end. */
static int hl_line(const Lang *L, const char *s, int n, int st, uint8_t *at)
{
    paint(at, 0, n, A_TEXT);
    if (n > HL_MAX)
        return ST_NONE;
    int i = 0;
    unsigned fl = L->flags;
    if (st) {
        const char *e = st == ST_COMMENT ? L->bc : st == ST_DQ3 ? "\"\"\"" : st == ST_SQ3 ? "'''" : "`";
        int color = st == ST_COMMENT ? H_COMMENT : H_STRING, q = find_str(s, n, 0, e);
        if (q < 0) {
            paint(at, 0, n, color);
            return st;
        }
        i = q + (int)strlen(e);
        paint(at, 0, i, color);
    } else {
        int k = 0;
        while (k < n && (s[k] == ' ' || s[k] == '\t'))
            k++;
        if ((fl & F_PRE) && k < n && s[k] == '#') {
            int e = k + 1;
            while (e < n && (s[e] == ' ' || isalpha((unsigned char)s[e])) && !(s[e] == ' ' && e > k + 1 && s[e - 1] != ' '))
                e++;
            paint(at, k, e, H_PRE);
            i = e;
            while (e < n && s[e] == ' ')
                e++;
            if (e < n && s[e] == '<' && find_str(s, e, k, "include") >= 0) {
                int q = find_str(s, n, e, ">");
                i = q < 0 ? n : q + 1;
                paint(at, e, i, H_STRING);
            }
        } else if (fl & F_DIFF) {
            int c = starts(s, n, 0, "@@") ? H_PRE
                    : starts(s, n, 0, "+++") || starts(s, n, 0, "---") || starts(s, n, 0, "diff ") ? H_KEYWORD
                    : n && s[0] == '+' ? H_STRING : n && s[0] == '-' ? A_CTRL : A_TEXT;
            paint(at, 0, n, c);
            return ST_NONE;
        } else if (fl & F_MD) {
            if (k < n && s[k] == '#') {
                paint(at, 0, n, H_KEYWORD);
                return ST_NONE;
            }
            if (k + 1 < n && strchr("-*+>", s[k]) && s[k + 1] == ' ')
                paint(at, k, k + 1, H_KEY);
        } else if (fl & F_KEYS) {
            if (k < n && s[k] == '[' && !(fl & F_DOLLAR)) {
                int e = find_str(s, n, k, "]");
                if (e > 0 && !strcmp(L->name, "Config")) {
                    paint(at, k, e + 1, H_PRE);
                    i = e + 1;
                }
            } else {
                while (k + 1 < n && s[k] == '-' && s[k + 1] == ' ')
                    k += 2;
                int e = k;
                while (e < n && !strchr(":=#;\"'{}(", s[e]) && s[e])
                    e++;
                if (e > k && e < n && (s[e] == '=' || (s[e] == ':' && (e + 1 == n || strchr(" \t=", s[e + 1]) || (fl & F_DOLLAR))))) {
                    paint(at, k, e, H_KEY);
                    i = e + 1;
                }
            }
        }
    }
    bool tag = false;
    while (i < n) {
        char c = s[i];
        if (L->bo && starts(s, n, i, L->bo)) {
            int e = find_str(s, n, i + (int)strlen(L->bo), L->bc);
            if (e < 0) {
                paint(at, i, n, H_COMMENT);
                return ST_COMMENT;
            }
            e += (int)strlen(L->bc);
            paint(at, i, e, H_COMMENT);
            i = e;
            continue;
        }
        if ((starts(s, n, i, L->lc) || starts(s, n, i, L->lc2)) &&
            !((fl & F_HASH) && (c == '#' || c == ';') && i > 0 && s[i - 1] != ' ' && s[i - 1] != '\t')) {
            paint(at, i, n, H_COMMENT);
            return ST_NONE;
        }
        if (fl & F_XML) {
            if (c == '<') {
                int e = i + 1;
                while (e < n && (is_word(s[e]) || strchr("/?!:-", s[e])) && s[e])
                    e++;
                paint(at, i, e, H_KEYWORD);
                tag = true;
                i = e;
                continue;
            }
            if (c == '>') {
                paint(at, i, i + 1, H_KEYWORD);
                tag = false;
                i++;
                continue;
            }
            if (c == '&') {
                int e = find_str(s, n, i, ";");
                if (e > 0 && e - i < 12) {
                    paint(at, i, e + 1, H_NUMBER);
                    i = e + 1;
                    continue;
                }
            }
            if (tag && is_word(c)) {
                int e = i;
                while (e < n && (is_word(s[e]) || s[e] == '-' || s[e] == ':'))
                    e++;
                paint(at, i, e, H_KEY);
                i = e;
                continue;
            }
            if (!tag) {
                i++;
                continue;
            }
        }
        if (c && strchr(L->quotes, c) && !((fl & F_KEYS) && i > 0 && is_word(s[i - 1]))) {
            if ((fl & F_TRIPLE) && i + 2 < n && s[i + 1] == c && s[i + 2] == c) {
                const char *t = c == '"' ? "\"\"\"" : "'''";
                int e = find_str(s, n, i + 3, t);
                if (e < 0) {
                    paint(at, i, n, H_STRING);
                    return c == '"' ? ST_DQ3 : ST_SQ3;
                }
                paint(at, i, e + 3, H_STRING);
                i = e + 3;
                continue;
            }
            int e = i + 1;
            while (e < n && s[e] != c)
                e += s[e] == '\\' && !(fl & F_NOESC) ? 2 : 1;
            if (e >= n) {
                if (c == '`' && (fl & F_TICK)) {
                    paint(at, i, n, H_STRING);
                    return ST_TICK;
                }
                if (c == '"')
                    paint(at, i, n, H_STRING);
                i = c == '"' ? n : i + 1; /* a lone ' is an apostrophe */
                continue;
            }
            e++;
            int color = H_STRING;
            if (fl & F_JSON) {
                int k = e;
                while (k < n && (s[k] == ' ' || s[k] == '\t'))
                    k++;
                if (k < n && s[k] == ':')
                    color = H_KEY;
            }
            paint(at, i, e, color);
            i = e;
            continue;
        }
        if (c == '$' && (fl & F_DOLLAR) && i + 1 < n) {
            int e = i + 1;
            if (s[e] == '{' || (s[e] == '(' && (fl & F_KEYS))) {
                int q = find_str(s, n, e, s[e] == '{' ? "}" : ")");
                e = q < 0 ? n : q + 1;
            } else if (is_word(s[e])) {
                while (e < n && is_word(s[e]))
                    e++;
            } else if (strchr("@#?$!*<^", s[e]) && s[e]) {
                e++;
            }
            paint(at, i, e, H_KEY);
            i = e;
            continue;
        }
        if (is_word(c)) {
            int e = i;
            bool num = isdigit((unsigned char)c);
            while (e < n && (is_word(s[e]) || (num && s[e] == '.')))
                e++;
            if (at && !(fl & F_MD))
                paint(at, i, e, num ? H_NUMBER : is_keyword(L, s + i, e - i) ? H_KEYWORD : A_TEXT);
            i = e;
            continue;
        }
        i++;
    }
    return ST_NONE;
}

static bool lang_states(const Lang *L) { return L->bo || (L->flags & (F_TRIPLE | F_TICK)); }

/* ---- 9 files ---------------------------------------------------------- */

#define MAXBUF 32
static Buf *bufs[MAXBUF];
static int  nbuf, curbuf;

static Buf *cur(void) { return bufs[curbuf]; }

static Buf *buf_new(void)
{
    static int ids;
    Buf *b = xcalloc(1, sizeof *b);
    b->id = ++ids;
    b->want = -1;
    b->follow = true;
    b->spaces = cfg.spaces;
    b->step = 4;
    lines_insert(b, 0, 1);
    return b;
}

static void buf_set_path(Buf *b, const char *path)
{
    char *p = xstrdup(path), *r = realpath(path, NULL), d[PATH_MAX];
    if (!r) {
        size_t n = strlen(path) + sizeof d + 2;
        r = xmalloc(n);
        if (path[0] == '/' || !getcwd(d, sizeof d))
            d[0] = 0;
        snprintf(r, n, "%s%s%s", d, d[0] ? "/" : "", path);
    }
    free(b->path);
    free(b->abs);
    b->path = p;
    b->abs = r;
}

static void buf_stat(Buf *b, const struct stat *st)
{
    b->exists = true;
    b->seen_set = b->told = false;
    b->dev = st->st_dev;
    b->ino = st->st_ino;
    b->size = st->st_size;
    b->mtime = st->st_mtim;
}

/* Reads a descriptor to its end. */
static bool read_all(int fd, size_t guess, char **res, size_t *len)
{
    size_t n = 0, cap = guess + 4096;
    char *s = malloc(cap);
    while (s) {
        ssize_t r = read(fd, s + n, cap - n);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0)
            break;
        if (r == 0) {
            *res = s;
            *len = n;
            return true;
        }
        n += (size_t)r;
        if (n == cap) {
            char *t = realloc(s, cap *= 2);
            if (!t)
                break;
            s = t;
        }
    }
    int e = s ? errno : ENOMEM;
    free(s);
    errno = e;
    return false;
}

static void detect_indent(Buf *b)
{
    int tabs = 0, spaces = 0, step = 0;
    for (int i = 0; i < b->n && i < 2000; i++) {
        const Line *l = ln(b, i);
        int k = 0;
        while (k < (int)l->len && l->s[k] == ' ')
            k++;
        if (l->len && l->s[0] == '\t')
            tabs++;
        else if (k >= 2 && k < (int)l->len && l->s[k] != '*') {
            spaces++;
            if (k <= 8 && (!step || k < step))
                step = k;
        }
    }
    if (tabs || spaces)
        b->spaces = spaces > tabs;
    else if (b->lang && (!strcmp(b->lang->name, "Python") || !strcmp(b->lang->name, "YAML")))
        b->spaces = true;
    if (b->lang && !strcmp(b->lang->name, "Makefile"))
        b->spaces = false;
    if (step)
        b->step = step;
    else if (b->lang && !strcmp(b->lang->name, "YAML"))
        b->step = 2;
}

/* Splits data into lines; takes ownership of it.  `plain`: it is our own UTF-8
 * text, so there is nothing to detect. */
static bool buf_fill(Buf *b, char *s, size_t n, bool plain)
{
    /* Text without any valid UTF-8 letters but with other bytes is Latin-1. */
    size_t bad = 0, multi = 0;
    for (size_t i = 0; i < n;) {
        uint64_t v;
        if (n - i >= 8 && (memcpy(&v, s + i, 8), !(v & 0x8080808080808080ull))) {
            i += 8;
            continue;
        }
        uint32_t c;
        int l = dec(s + i, (int)(n - i > 8 ? 8 : n - i), &c);
        bad += (c & ~0xffu) == BAD;
        multi += l > 1;
        i += (size_t)l;
    }
    if (bad && !multi && !plain) {
        char *t = xmalloc(n + bad);
        size_t o = 0;
        for (size_t i = 0; i < n; i++)
            o += (size_t)enc((unsigned char)s[i], t + o);
        free(s);
        s = t;
        n = o;
        b->latin1 = true;
    }
    size_t lines = 1, crlf = 0, longest = 0;
    for (const char *p = s, *e = s + n, *q; p < e && (q = memchr(p, '\n', (size_t)(e - p))); p = q + 1) {
        lines++;
        crlf += q > s && q[-1] == '\r';
    }
    if (lines > INT_MAX / 4) {
        free(s);
        errno = EFBIG;
        return false;
    }
    b->crlf = !plain && lines > 1 && crlf == lines - 1;
    lines_insert(b, 0, (int)lines - 1);
    const char *p = s, *e = s + n;
    for (int i = 0; i < b->n; i++) {
        const char *q = p < e ? memchr(p, '\n', (size_t)(e - p)) : NULL;
        size_t len = (size_t)((q ? q : e) - p);
        if (len > longest)
            longest = len;
        if (q && b->crlf)
            len--;
        Line *l = ln(b, i);
        l->s = s + (p - s);
        l->len = (uint32_t)len;
        p = q ? q + 1 : e;
    }
    b->blob = s;
    if (longest >= LINE_MAX_LEN) {
        errno = EFBIG;
        return false;
    }
    return true;
}

/* NULL and errno on failure.  A missing file gives an empty buffer. */
static Buf *buf_load(const char *path)
{
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY);
    if (fd < 0 && errno != ENOENT)
        return NULL;
    Buf *b = buf_new();
    buf_set_path(b, path);
    if (fd >= 0) {
        char *s = NULL;
        size_t n = 0;
        bool ok = fstat(fd, &st) == 0;
        if (ok && !S_ISREG(st.st_mode) && !S_ISFIFO(st.st_mode)) {
            errno = S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
            ok = false;
        }
        ok = ok && read_all(fd, S_ISREG(st.st_mode) ? (size_t)st.st_size : 0, &s, &n);
        int e = errno;
        close(fd);
        errno = e;
        if (!ok || !buf_fill(b, s, n, false)) {
            e = errno;
            buf_free(b);
            errno = e;
            return NULL;
        }
        buf_stat(b, &st);
        if (st.st_size)
            b->size = (off_t)n; /* a log can grow while it is read */
        b->readonly = access(path, W_OK) != 0;
        b->base = BASE_SAME;
    }
    b->lang = lang_find(b);
    detect_indent(b);
    return b;
}

static bool buf_write(const Buf *b, int fd)
{
    static char o[65536];
    size_t n = 0;
    for (int i = 0; i < b->n; i++) {
        const Line *l = ln(b, i);
        size_t k = 0;
        while (k < l->len) {
            if (n + 8 > sizeof o) {
                if (!write_all(fd, o, n))
                    return false;
                n = 0;
            }
            if (b->latin1) {
                uint32_t c;
                k += (size_t)dec(l->s + k, (int)(l->len - k), &c);
                o[n++] = (char)(c & 0xff); /* the caller has checked the range */
            } else {
                size_t m = l->len - k;
                if (m > sizeof o - n)
                    m = sizeof o - n;
                memcpy(o + n, l->s + k, m);
                n += m;
                k += m;
            }
        }
        if (n + 8 > sizeof o) {
            if (!write_all(fd, o, n))
                return false;
            n = 0;
        }
        if (i < b->n - 1) {
            if (b->crlf)
                o[n++] = '\r';
            o[n++] = '\n';
        }
    }
    return write_all(fd, o, n);
}

static bool fits_latin1(const Buf *b)
{
    for (int i = 0; i < b->n; i++) {
        const Line *l = ln(b, i);
        for (uint32_t k = 0; k < l->len; k++)
            if ((unsigned char)l->s[k] >= 0xc4) /* U+0100 and up */
                return false;
    }
    return true;
}

static bool copy_xattrs(const char *from, int fd)
{
    ssize_t n = listxattr(from, NULL, 0);
    if (n <= 0)
        return n == 0 || errno == ENOTSUP;
    char *names = xmalloc((size_t)n), *val = NULL;
    bool ok = (n = listxattr(from, names, (size_t)n)) >= 0;
    for (char *p = names; ok && p < names + n; p += strlen(p) + 1) {
        ssize_t k = getxattr(from, p, NULL, 0);
        ok = k >= 0;
        if (!ok)
            break;
        val = xrealloc(val, (size_t)k);
        k = getxattr(from, p, val, (size_t)k);
        ok = k >= 0 && fsetxattr(fd, p, val, (size_t)k, 0) == 0;
    }
    free(val);
    free(names);
    return ok;
}

/* Writes a new file next to the old one and renames it over, so that a full
 * disk or a lost connection never leaves half a file.  Returns 1 done, 0 not
 * possible here (write in place instead), -1 failed with errno. */
static int save_rename(const Buf *b, const char *real, const struct stat *st)
{
    if (st->st_nlink != 1)
        return 0;
    const char *name = base_name(real);
    size_t cap = strlen(real) + 32;
    char *tmp = xmalloc(cap);
    snprintf(tmp, cap, "%.*s.%.200s.XXXXXX", (int)(name - real), real, name);
    int fd = mkostemp(tmp, O_CLOEXEC);
    if (fd < 0) {
        free(tmp);
        return 0;
    }
    struct stat t;
    int res = 0, e = 0;
    if (fstat(fd, &t) == 0 &&
        ((t.st_uid == st->st_uid && t.st_gid == st->st_gid) || fchown(fd, st->st_uid, st->st_gid) == 0) &&
        fchmod(fd, st->st_mode & 07777) == 0 && copy_xattrs(real, fd)) {
        res = buf_write(b, fd) && fsync(fd) == 0 && rename(tmp, real) == 0 ? 1 : -1;
        e = errno;
    }
    close(fd);
    if (res != 1)
        unlink(tmp);
    free(tmp);
    errno = e;
    return res;
}

static bool buf_save(Buf *b, const char *path)
{
    struct stat st;
    bool existed = stat(path, &st) == 0;
    if (existed && !S_ISREG(st.st_mode)) {
        errno = S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
        return false;
    }
    if (existed && access(path, W_OK) != 0)
        return false;
    int r = 0;
    char *real = existed ? realpath(path, NULL) : NULL;
    if (real)
        r = save_rename(b, real, &st);
    int e = errno;
    free(real);
    errno = e;
    if (r < 0)
        return false;
    if (r == 0) {
        int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
        if (fd < 0)
            return false;
        bool ok = buf_write(b, fd);
        off_t end = ok ? lseek(fd, 0, SEEK_CUR) : 0;
        ok = ok && ftruncate(fd, end) == 0 && (fsync(fd) == 0 || errno == EINVAL);
        e = errno;
        if (close(fd) != 0 && ok) {
            ok = false;
            e = errno;
        }
        if (!ok && !existed)
            unlink(path);
        errno = e;
        if (!ok)
            return false;
    }
    if (stat(path, &st) == 0)
        buf_stat(b, &st);
    return true;
}

/* ~/.local/state/dcedit/NAME: backups and the list of recent files */
static bool state_path(char *p, size_t cap, const char *name, bool make)
{
    const char *x = getenv("XDG_STATE_HOME"), *h = getenv("HOME");
    char d[PATH_MAX - 300];
    int n;
    if (x && *x) {
        n = snprintf(d, sizeof d, "%s", x);
    } else if (h && *h) {
        if (make && snprintf(d, sizeof d, "%s/.local", h) < (int)sizeof d)
            mkdir(d, 0700);
        n = snprintf(d, sizeof d, "%s/.local/state", h);
    } else {
        return false;
    }
    if (n >= (int)sizeof d)
        return false;
    if (make)
        mkdir(d, 0700);
    snprintf(p, cap, "%s/dcedit", d);
    if (make)
        mkdir(p, 0700);
    n = snprintf(p, cap, "%s/dcedit/%s", d, name);
    return n > 0 && (size_t)n < cap;
}

/* Backups.  Changed text is written to the state directory every 30 seconds
 * and when the connection is lost.  The name starts with a hash of the path, so
 * that the backups of a file are found when it is opened again. */

static uint64_t path_hash(const Buf *b)
{
    uint64_t h = 14695981039346656037ull; /* FNV-1a */
    for (const char *s = b->abs; s && *s; s++)
        h = (h ^ (unsigned char)*s) * 1099511628211ull;
    return b->abs ? h : 0;
}

static bool backup_write(Buf *b) /* does not allocate memory */
{
    char p[PATH_MAX], t[PATH_MAX + 8], h[PATH_MAX + 100];
    if (!b->bak[0])
        snprintf(b->bak, sizeof b->bak, "%016llx-%d-%d-%.100s.bak", (unsigned long long)path_hash(b), (int)getpid(),
                 b->id, b->path ? base_name(b->path) : "untitled");
    if (!state_path(p, sizeof p, b->bak, true))
        return false;
    snprintf(t, sizeof t, "%s.tmp", p);
    int fd = open(t, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return false;
    int n = snprintf(h, sizeof h, "dcedit-backup 1\nlatin1 %d\ncrlf %d\npath %s\n", b->latin1, b->crlf,
                     b->abs ? b->abs : "");
    Buf plain = *b;
    plain.latin1 = plain.crlf = false;
    bool ok = n < (int)sizeof h && write_all(fd, h, (size_t)n) && buf_write(&plain, fd);
    ok = close(fd) == 0 && ok && rename(t, p) == 0;
    if (!ok)
        unlink(t);
    return ok;
}

static void backup_remove(Buf *b)
{
    char p[PATH_MAX];
    if (b->bak[0] && state_path(p, sizeof p, b->bak, false))
        unlink(p);
    b->bak[0] = 0;
    b->bak_due = 0;
    b->bak_changes = b->changes;
}

static void backup_run(void)
{
    for (int i = 0; i < nbuf; i++) {
        Buf *b = bufs[i];
        if (!is_dirty(b)) {
            if (b->bak[0])
                backup_remove(b);
            b->bak_due = 0;
        } else if (cfg.backup && b->changes != b->bak_changes) {
            int64_t t = now_ms();
            if (!b->bak_due) {
                b->bak_due = t + imax(b->bak_wait, cfg.backup * 1000);
            } else if (t >= b->bak_due) {
                backup_write(b);
                b->bak_changes = b->changes;
                b->bak_due = 0;
                b->bak_wait = (int)(now_ms() - t) * 100; /* large files less often */
            }
        }
    }
}

/* The connection was lost or the program is being stopped: keep unsaved work.
 * Returns the number of files; `where` is the last one that had to go to
 * NAME.save because there is no state directory. */
static int rescue(char *where, size_t cap)
{
    int count = 0;
    for (int i = 0; i < nbuf; i++) {
        Buf *b = bufs[i];
        if (!is_dirty(b))
            continue;
        if (backup_write(b)) {
            count++;
            continue;
        }
        char p[PATH_MAX];
        int fd = -1;
        for (int k = 0; k < 200 && fd < 0; k++) {
            char num[16] = "";
            if (k % 100)
                snprintf(num, sizeof num, ".%d", k % 100);
            if (b->path && k < 100)
                snprintf(p, sizeof p, "%s.save%s", b->path, num);
            else /* untitled, or the directory cannot be written to */
                snprintf(p, sizeof p, "/tmp/%.200s.save%s", b->path ? base_name(b->path) : "dcedit", num);
            fd = open(p, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            if (fd < 0 && errno != EEXIST && k < 100)
                k = 99;
        }
        if (fd < 0)
            continue;
        if (b->latin1 && !fits_latin1(b))
            b->latin1 = false;
        if (buf_write(b, fd)) {
            count++;
            snprintf(where, cap, "%s", p);
        }
        close(fd);
    }
    return count;
}

static void rescue_report(int n, const char *p)
{
    if (n && p[0])
        fprintf(stderr, "dcedit: unsaved changes were kept in %s\n", p);
    else if (n)
        fprintf(stderr, "dcedit: unsaved changes were kept; open the file again to get them back\n");
}

static void session_save(void);
static void history_note(const Buf *b);

static void hangup(void)
{
    char p[PATH_MAX] = "";
    int n = rescue(p, sizeof p);
    for (int i = 0; i < nbuf; i++)
        if (i != curbuf)
            history_note(bufs[i]);
    if (nbuf) {
        history_note(cur());
        session_save();
    }
    term_restore();
    rescue_report(n, p);
    _exit(1);
}

static void die(const char *why)
{
    static bool again;
    char p[PATH_MAX] = "";
    int n = 0;
    if (!again) {
        again = true;
        n = rescue(p, sizeof p);
    }
    term_restore();
    fprintf(stderr, "dcedit: %s\n", why);
    rescue_report(n, p);
    _exit(1);
}

/* settings: ~/.config/dcedit/config */
static bool config_path(char *p, size_t cap, bool make)
{
    const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
    char d[PATH_MAX - 32];
    if (x && *x)
        snprintf(d, sizeof d, "%s", x);
    else if (h && *h)
        snprintf(d, sizeof d, "%s/.config", h);
    else
        return false;
    if (make)
        mkdir(d, 0700);
    snprintf(p, cap, "%s/dcedit", d);
    if (make)
        mkdir(p, 0700);
    snprintf(p, cap, "%s/dcedit/config", d);
    return true;
}

static void config_load(void)
{
    char p[PATH_MAX], l[PATH_MAX], k[64], v[64];
    FILE *f = config_path(p, sizeof p, false) ? fopen(p, "re") : NULL;
    dk_load(&shared);
    cfg.theme = imax(shared.theme, 0);
    if (dk_config_path(l, sizeof l), dk_get(l, "theme", v, sizeof v) && theme_find(v) >= 0)
        cfg.theme = theme_find(v); /* blue is known only here */
    if (!f)
        return;
    /* Older versions wrote "dark" unasked with every other setting. */
    if (dk_get(p, "theme", v, sizeof v) && strcmp(v, "dark") && theme_find(v) >= 0) {
        cfg.theme = theme_find(v);
        snprintf(cfg.own_theme, sizeof cfg.own_theme, "%s", v);
    }
    while (fgets(l, sizeof l, f)) {
        if (l[0] == '#' || sscanf(l, " %63[a-z] = %63s", k, v) != 2)
            continue;
        bool on = !strcmp(v, "on");
        if (!strcmp(k, "tab"))
            cfg.tab = clamp(atoi(v), 1, 16);
        else if (!strcmp(k, "numbers"))
            cfg.numbers = on;
        else if (!strcmp(k, "syntax"))
            cfg.syntax = on;
        else if (!strcmp(k, "spaces"))
            cfg.spaces = on;
        else if (!strcmp(k, "indent"))
            cfg.indent = on;
        else if (!strcmp(k, "wrap"))
            cfg.wrap = on;
        else if (!strcmp(k, "marks"))
            cfg.marks = on;
        else if (!strcmp(k, "invisibles"))
            cfg.blanks = on;
        else if (!strcmp(k, "session"))
            cfg.session = on;
        else if (!strcmp(k, "history"))
            cfg.history = on;
        else if (!strcmp(k, "backup"))
            cfg.backup = clamp(atoi(v), 0, 3600);
    }
    fclose(f);
}

static void config_save(void)
{
    char p[PATH_MAX];
    FILE *f = config_path(p, sizeof p, true) ? fopen(p, "we") : NULL;
    if (!f)
        return;
    fprintf(f, "# dcedit settings, written by the Options and View menus\n"
               "%s%s%stab = %d\nnumbers = %s\nsyntax = %s\nspaces = %s\nindent = %s\nwrap = %s\nmarks = %s\n"
               "invisibles = %s\nsession = %s\n"
               "# remember recent files and the place in them\nhistory = %s\n"
               "# seconds between automatic backups of unsaved text, 0 = off\nbackup = %d\n",
            *cfg.own_theme ? "theme = " : "", cfg.own_theme, *cfg.own_theme ? "\n" : "", cfg.tab, cfg.numbers ? "on" : "off", cfg.syntax ? "on" : "off",
            cfg.spaces ? "on" : "off", cfg.indent ? "on" : "off", cfg.wrap ? "on" : "off",
            cfg.marks ? "on" : "off", cfg.blanks ? "on" : "off", cfg.session ? "on" : "off", cfg.history ? "on" : "off", cfg.backup);
    fclose(f);
}

/* recent files, newest first: "LINE BYTE[,BOOKMARK]... PATH" */
#define HISTORY 50
static struct {
    int   line, x;
    char *marks; /* ",LINE,LINE" */
    char *path;
} hist[HISTORY];
static int nhist;

static void history_drop(int i)
{
    free(hist[i].path);
    free(hist[i].marks);
    memmove(hist + i, hist + i + 1, (size_t)(nhist - i - 1) * sizeof *hist);
    nhist--;
}

static void history_load(void)
{
    char p[PATH_MAX], l[PATH_MAX + 1300];
    FILE *f = cfg.history && state_path(p, sizeof p, "recent", false) ? fopen(p, "re") : NULL;
    if (!f)
        return;
    while (nhist)
        history_drop(nhist - 1);
    while (nhist < HISTORY && fgets(l, sizeof l, f)) {
        int line, x, at = 0;
        l[strcspn(l, "\n")] = 0;
        if (sscanf(l, "%d %d%n", &line, &x, &at) < 2)
            continue;
        size_t k = strspn(l + at, ",0123456789");
        if (l[at + (int)k] != ' ' || l[at + (int)k + 1] != '/')
            continue;
        l[at + (int)k] = 0;
        hist[nhist].marks = xstrdup(l + at);
        at += (int)k + 1;
        hist[nhist].line = line;
        hist[nhist].x = x;
        hist[nhist++].path = xstrdup(l + at);
    }
    fclose(f);
}

static int history_find(const Buf *b)
{
    for (int i = 0; b->abs && i < nhist; i++)
        if (!strcmp(hist[i].path, b->abs))
            return i;
    return -1;
}

/* a file that is worth remembering */
static bool memorable(const Buf *b)
{
    return cfg.history && b->exists && b->abs && !strchr(b->abs, '\n') && !strstr(b->abs, "/.git/") &&
           strncmp(b->abs, "/proc/", 6) && strncmp(b->abs, "/dev/", 5);
}

/* Puts the file, the place of the cursor and the bookmarks first in the list. */
static void history_note(const Buf *b)
{
    char p[PATH_MAX], t[PATH_MAX + 8], m[1200] = "";
    if (!memorable(b))
        return;
    history_load(); /* another dcedit may have changed it */
    int i = history_find(b);
    if (i >= 0)
        history_drop(i);
    if (nhist == HISTORY)
        history_drop(nhist - 1);
    memmove(hist + 1, hist, (size_t)nhist * sizeof *hist);
    nhist++;
    hist[0].line = b->c.y;
    hist[0].x = b->c.x;
    hist[0].path = xstrdup(b->abs);
    for (int k = 0, at = 0; k < b->nbm && k < 100; k++)
        at += snprintf(m + at, sizeof m - (size_t)at, ",%d", b->bm[k]);
    hist[0].marks = xstrdup(m);
    if (!state_path(p, sizeof p, "recent", true))
        return;
    snprintf(t, sizeof t, "%s.%d", p, (int)getpid());
    int fd = open(t, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!f)
        return;
    for (i = 0; i < nhist; i++)
        fprintf(f, "%d %d%s %s\n", hist[i].line, hist[i].x, hist[i].marks, hist[i].path);
    if (fclose(f) != 0 || rename(t, p) != 0)
        unlink(t);
}

/* ---- 10 drawing ------------------------------------------------------- */

static char message[256];
static bool message_bad;

static void say(bool bad, const char *f, ...) __attribute__((format(printf, 2, 3)));
static void say(bool bad, const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    vsnprintf(message, sizeof message, f, ap);
    va_end(ap);
    message_bad = bad;
}

/* Makes the text of b that of n as one undoable change of the part that
 * differs.  Returns false if the text is the same. */
static bool buf_adopt(Buf *b, const Buf *n)
{
    int max = imin(b->n, n->n), pre = 0, suf = 0;
    const Line *l, *m;
    while (pre < max && (l = ln(b, pre), m = ln(n, pre), l->len == m->len) && (!l->len || !memcmp(l->s, m->s, l->len)))
        pre++;
    if (pre == b->n && pre == n->n)
        return false;
    while (suf < max - pre && (l = ln(b, b->n - 1 - suf), m = ln(n, n->n - 1 - suf), l->len == m->len) &&
           (!l->len || !memcmp(l->s, m->s, l->len)))
        suf++;
    Pos s = {0, 0}, e, f; /* s..e in b becomes s..f of n */
    if (pre) {
        s = (Pos){pre - 1, (int)ln(b, pre - 1)->len};
        e = (Pos){b->n - suf - 1, (int)ln(b, b->n - suf - 1)->len};
        f = (Pos){n->n - suf - 1, (int)ln(n, n->n - suf - 1)->len};
    } else if (suf) {
        e = (Pos){b->n - suf, 0};
        f = (Pos){n->n - suf, 0};
    } else {
        e = (Pos){b->n - 1, (int)ln(b, b->n - 1)->len};
        f = (Pos){n->n - 1, (int)ln(n, n->n - 1)->len};
    }
    size_t len;
    char *t = get_range(n, s, f, &len);
    View v = view_get(b);
    int from = mark_find(b, pre), kept = mark_find(b, b->n - suf) - from; /* marks of lines that are replaced */
    int *old = kept ? memcpy(xmalloc((size_t)kept * sizeof *old), b->bm + from, (size_t)kept * sizeof *old) : NULL;
    group_begin(b);
    ed_delete(b, s, e, JOIN_NONE);
    Pos end = ed_insert(b, s, t, len, JOIN_NONE);
    group_end(b);
    for (int i; kept && (i = mark_find(b, pre)) < b->nbm && b->bm[i] < n->n - suf;)
        mark_set(b, b->bm[i], false);
    for (int i = 0; i < kept; i++)
        if (old[i] < n->n - suf)
            mark_set(b, old[i], true);
    free(old);
    free(t);
    int keep = v.c.y; /* a line that was replaced keeps its number */
    bool inside = pos_cmp(v.c, s) > 0 && pos_cmp(v.c, e) < 0;
    shift_view(&v, shift_delete, s, e);
    shift_view(&v, shift_insert, s, end);
    if (inside)
        v.c = (Pos){clamp(keep, s.y, end.y), 0};
    l = ln(b, v.c.y);
    v.c.x = inside ? imin(b->c.x, (int)l->len) : v.c.x;
    while (v.c.x > 0 && v.c.x < (int)l->len && (l->s[v.c.x] & 0xc0) == 0x80)
        v.c.x--;
    v.sel = v.mark = false;
    view_set(b, v);
    return true;
}

static void to_end(Pos *c, const Buf *b) { *c = (Pos){b->n - 1, (int)ln(b, b->n - 1)->len}; }

/* Reads the file again.  Returns 1 changed, 0 the same text, -1 failed. */
static int buf_reload(Buf *b)
{
    Buf *n = buf_load(b->path);
    if (!n || !n->exists) {
        buf_free(n);
        return -1;
    }
    bool tail = b->tail;
    base_set(b, BASE_NONE);
    int changed = buf_adopt(b, n);
    base_set(b, BASE_SAME);
    b->crlf = n->crlf;
    b->latin1 = n->latin1;
    b->readonly = n->readonly;
    b->exists = true;
    b->seen_set = b->told = false;
    b->dev = n->dev, b->ino = n->ino;
    b->size = n->size;
    b->mtime = n->mtime;
    b->meta_dirty = false;
    b->saved = b->upos;
    b->tail = tail;
    buf_free(n);
    return changed;
}

static bool disk_differs(const Buf *b, const struct stat *st)
{
    if (!st->st_size && !b->size) /* files of /proc always look new */
        return false;
    return st->st_size != b->size || st->st_mtim.tv_sec != b->mtime.tv_sec || st->st_mtim.tv_nsec != b->mtime.tv_nsec ||
           st->st_ino != b->ino || st->st_dev != b->dev;
}

/* Follows a growing file. */
static bool tail_check(Buf *b)
{
    struct stat st;
    if (stat(b->path, &st) != 0 || !disk_differs(b, &st))
        return false;
    if (st.st_dev == b->dev && st.st_ino == b->ino && st.st_size == b->size) {
        b->mtime = st.st_mtim; /* more was read the last time than stat had seen */
        return false;
    }
    bool end = b->c.y == b->n - 1, other_end = split && other_buf == b && other.c.y == b->n - 1;
    if (st.st_dev != b->dev || st.st_ino != b->ino || st.st_size < b->size) {
        if (buf_reload(b) < 1) /* replaced or cut short, such as by logrotate */
            return false;
    } else {
        char *s = NULL;
        size_t n = 0, o = 0;
        int fd = open(b->path, O_RDONLY | O_CLOEXEC);
        bool ok = fd >= 0 && lseek(fd, b->size, SEEK_SET) == b->size && read_all(fd, (size_t)(st.st_size - b->size), &s, &n);
        if (fd >= 0)
            close(fd);
        if (!ok || !n) {
            free(s);
            return false;
        }
        b->size += (off_t)n;
        b->mtime = st.st_mtim;
        base_set(b, BASE_NONE);
        if (b->latin1) {
            char *t = xmalloc(2 * n);
            for (size_t i = 0; i < n; i++)
                o += (size_t)enc((unsigned char)s[i], t + o);
            free(s);
            s = t;
            n = o;
        }
        if (b->crlf) { /* the CR of a line break can be in the previous part */
            Line *l = ln(b, b->n - 1);
            if (s[0] == '\n' && l->len && l->s[l->len - 1] == '\r')
                raw_delete(b, (Pos){b->n - 1, (int)l->len - 1}, (Pos){b->n - 1, (int)l->len});
            o = 0;
            for (size_t i = 0; i < n; i++)
                if (!(s[i] == '\r' && i + 1 < n && s[i + 1] == '\n'))
                    s[o++] = s[i];
            n = o;
        }
        Pos p;
        to_end(&p, b);
        raw_insert(b, p, s, n);
        free(s);
        base_set(b, BASE_SAME);
    }
    if (end) {
        to_end(&b->c, b);
        b->sel = false;
        b->follow = true;
    }
    if (other_end) {
        to_end(&other.c, b);
        other.sel = false;
        other.follow = true;
    }
    return true;
}

/* Notices changes by other programs.  A file without unsaved changes is read
 * again once it has stayed the same for a moment. */
static bool disk_check(Buf *b)
{
    struct stat st;
    if (stat(b->path, &st) != 0) {
        if (b->told || errno != ENOENT)
            return false;
        b->told = true;
        say(true, "%.150s was deleted by another program. Ctrl+S writes it again.", base_name(b->path));
        return true;
    }
    if (!S_ISREG(st.st_mode) || !disk_differs(b, &st)) {
        b->seen_set = b->told = false;
        return false;
    }
    if (!b->seen_set || b->seen_size != st.st_size || b->seen.tv_sec != st.st_mtim.tv_sec ||
        b->seen.tv_nsec != st.st_mtim.tv_nsec) {
        b->seen_set = true;
        b->seen_size = st.st_size;
        b->seen = st.st_mtim;
        return false;
    }
    if (is_dirty(b)) {
        if (b->told)
            return false;
        b->told = true;
        say(true, "%.100s was changed by another program. File, Reload shows the new text.", base_name(b->path));
        return true;
    }
    if (buf_reload(b) < 1)
        return false;
    say(false, "%.100s was changed by another program and read again.", base_name(b->path));
    return true;
}

static bool visible(const Buf *b) { return b == cur() || (split && other_buf == b); }

static bool hunks_late(const Buf *b)
{
    return cfg.marks && b->base == BASE_LINES && b->hunk_changes != b->changes && visible(b);
}

static bool watch_files(void)
{
    bool any = false;
    for (int i = 0; i < nbuf; i++) {
        Buf *b = bufs[i];
        if (hunks_late(b)) {
            hunks_update(b, true);
            any = true;
        }
        if (!b->path || !b->exists)
            continue;
        if (b->tail)
            any = tail_check(b) || any;
        else if (visible(b))
            any = disk_check(b) || any;
    }
    return any;
}

/* how long to wait for input, in ms; -1: no limit */
static int idle_wait(void)
{
    int64_t t = -1;
    for (int i = 0; i < nbuf; i++) {
        const Buf *b = bufs[i];
        if (b->bak_due) {
            int64_t d = b->bak_due - now_ms();
            d = d < 0 ? 0 : d;
            t = t < 0 || d < t ? d : t;
        }
        int w = !in_editor || !b->path || !b->exists ? -1 : b->tail ? 300 : visible(b) ? 1000 : -1;
        if (in_editor && hunks_late(b))
            w = 300;
        if (w >= 0 && (t < 0 || w < t))
            t = w;
    }
    return (int)t;
}

static uint32_t glyph(uint32_t u, uint32_t a) { return ascii_only ? a : u; }

static int gutter(const Buf *b)
{
    int w = 0;
    if (cfg.numbers)
        for (int n = imax(b->n, 999); n; n /= 10)
            w++;
    return w ? w + 1 : 0;
}

/* Windows.  All sizes are those of window `geo`, which is the active one
 * except while the other one is being drawn. */
static int geo;
static int split_rows; /* height of the upper window, 0: half */

static bool split_on(void) { return split && H >= 10; }
static int upper_rows(void) { return clamp(split_rows ? split_rows : (H - 5) / 2, 2, H - 7); }
static int text_y(void) { return split_on() && geo ? 3 + upper_rows() : 2; }
static int text_h(void) { return !split_on() ? imax(H - 4, 1) : geo ? H - 5 - upper_rows() : upper_rows(); }
static int text_x(const Buf *b) { return 1 + gutter(b); }
static int text_w(const Buf *b) { return imax(W - 2 - gutter(b), 1); }

static int advance(uint32_t c, int v) { return c == '\t' ? v + cfg.tab - v % cfg.tab : v + cwidth(c); }

/* column of byte x, counted from byte `from` */
static int row_col(const Line *l, int from, int x)
{
    int v = 0;
    for (int i = from; i < x && i < (int)l->len;) {
        uint32_t c;
        i += dec(l->s + i, (int)l->len - i, &c);
        v = advance(c, v);
    }
    return v;
}

static int x_to_col(const Line *l, int x) { return row_col(l, 0, x); }

static int row_x(const Line *l, int from, int to, int col)
{
    int v = 0, i = from;
    while (i < to) {
        uint32_t c;
        dec(l->s + i, to - i, &c);
        v = advance(c, v);
        if (v > col)
            break;
        i = next_char(l->s, (int)l->len, i);
    }
    return i;
}

/* Rows.  Without word wrap a row is a line.  With it a line has one or more
 * rows, and a row is named by its line and the byte it starts at. */

/* start of the next row of the same line, or -1 */
static int row_end(const Buf *b, const Line *l, int x)
{
    if (!cfg.wrap)
        return -1;
    int w = imax(text_w(b) - 1, 4), v = 0, brk = -1, n = (int)l->len;
    for (int i = x; i < n;) {
        uint32_t c;
        int k = dec(l->s + i, n - i, &c), nv = advance(c, v);
        if (nv > w && i > x) {
            if (c == ' ') /* a space may hang over the edge */
                return i + 1 < n ? i + 1 : -1;
            return brk > x ? brk : i;
        }
        v = nv;
        i += k;
        if (c == ' ' || c == '\t')
            brk = i;
    }
    return -1;
}

/* start of the row that byte x is in */
static int row_start(const Buf *b, int y, int x)
{
    static struct { /* the rows of the last long line */
        int id, y, w, tab, n, cap;
        uint32_t changes;
        int *at;
    } m;
    const Line *l = ln(b, y);
    int r = 0, e;
    if (!cfg.wrap)
        return 0;
    if (l->len < 4000) {
        while ((e = row_end(b, l, r)) >= 0 && e <= x)
            r = e;
        return r;
    }
    if (m.id != b->id || m.y != y || m.w != text_w(b) || m.tab != cfg.tab || m.changes != b->changes) {
        m.id = b->id, m.y = y, m.w = text_w(b), m.tab = cfg.tab, m.changes = b->changes;
        m.n = 0;
        for (e = 0; e >= 0; e = row_end(b, l, e)) {
            if (m.n == m.cap)
                m.at = xrealloc(m.at, (size_t)(m.cap = m.cap * 2 + 256) * sizeof *m.at);
            m.at[m.n++] = e;
        }
    }
    int lo = 0, hi = m.n - 1;
    while (lo < hi) {
        int k = (lo + hi + 1) / 2;
        if (m.at[k] <= x)
            lo = k;
        else
            hi = k - 1;
    }
    return m.at[lo];
}

static bool row_next(const Buf *b, Pos *r)
{
    int e = row_end(b, ln(b, r->y), r->x);
    if (e >= 0)
        r->x = e;
    else if (r->y < b->n - 1)
        *r = (Pos){r->y + 1, 0};
    else
        return false;
    return true;
}

static bool row_prev(const Buf *b, Pos *r)
{
    if (r->x > 0)
        r->x = row_start(b, r->y, r->x - 1);
    else if (r->y > 0)
        *r = (Pos){r->y - 1, row_start(b, r->y - 1, (int)ln(b, r->y - 1)->len)};
    else
        return false;
    return true;
}

static Pos cursor_row(const Buf *b) { return (Pos){b->c.y, row_start(b, b->c.y, b->c.x)}; }

/* Rows from p to q, or limit + 1 (with its sign) if there are more. */
static int row_distance(const Buf *b, Pos p, Pos q, int limit)
{
    int s = pos_cmp(p, q) <= 0 ? 1 : -1, n = 0;
    if (!cfg.wrap)
        return clamp(q.y - p.y, -limit - 1, limit + 1);
    if (s < 0) {
        Pos t = p;
        p = q;
        q = t;
    }
    while (n <= limit && pos_cmp(p, q) < 0 && row_next(b, &p))
        n++;
    return s * n;
}

/* the top row that shows the end of the file */
static Pos last_top(const Buf *b)
{
    int h = text_h();
    if (!cfg.wrap)
        return (Pos){imax(b->n - h, 0), 0};
    Pos r = {b->n - 1, row_start(b, b->n - 1, (int)ln(b, b->n - 1)->len)};
    while (--h > 0 && row_prev(b, &r))
        ;
    return r;
}

/* The first visible row.  Editing can leave topx inside a row or past the end
 * of the line until the next time the window is drawn. */
static Pos top_row(const Buf *b)
{
    int y = clamp(b->top, 0, b->n - 1);
    return (Pos){y, row_start(b, y, b->topx)};
}

static void scroll_rows(Buf *b, int d)
{
    Pos t = top_row(b), end = last_top(b);
    if (!cfg.wrap)
        t.y = clamp(t.y + d, 0, b->n - 1);
    else
        for (int i = abs(d); i > 0 && (d > 0 ? row_next(b, &t) : row_prev(b, &t)); i--)
            ;
    if (d > 0 && pos_cmp(t, end) > 0)
        t = end;
    b->top = t.y;
    b->topx = t.x;
}

/* the place in the text under a place on the screen */
static Pos screen_pos(const Buf *b, int mx, int my)
{
    Pos r = top_row(b);
    int k = my - text_y();
    if (k < 0)
        row_prev(b, &r);
    for (k = imin(k, text_h()); k > 0 && row_next(b, &r); k--)
        ;
    const Line *l = ln(b, r.y);
    int e = row_end(b, l, r.x), x = row_x(l, r.x, e < 0 ? (int)l->len : e, imax(mx - text_x(b), 0) + b->left);
    return (Pos){r.y, e >= 0 && x >= e ? prev_char(l->s, e) : x};
}

static bool col_on(const Buf *b) { return b->sel && b->col; }
static bool has_sel(const Buf *b) { return b->sel && !b->col && pos_cmp(b->an, b->c) != 0; }

/* the columns of line y that are in the block */
static bool col_row(const Buf *b, int y, int *c0, int *c1)
{
    if (!col_on(b) || y < imin(b->an.y, b->c.y) || y > imax(b->an.y, b->c.y))
        return false;
    *c0 = imin(b->ca, b->cc);
    *c1 = imax(b->ca, b->cc);
    return true;
}

static void sel_range(const Buf *b, Pos *s, Pos *e)
{
    bool fwd = pos_cmp(b->an, b->c) < 0;
    *s = fwd ? b->an : b->c;
    *e = fwd ? b->c : b->an;
}

static void handle(const Ev *e);
static const char *title_of(const Buf *b) { return b->path ? b->path : "Untitled"; }

static void scroll_to_cursor(Buf *b)
{
    int h = text_h(), w = text_w(b);
    Pos t = top_row(b);
    b->top = t.y;
    b->topx = t.x;
    if (cfg.wrap)
        b->left = 0;
    if (!b->follow)
        return;
    Pos r = cursor_row(b);
    int d = row_distance(b, t, r, 2 * h);
    if (d < 0 || d >= h) {
        bool last = r.y == b->n - 1; /* the end of the file goes to the bottom, other far places to the middle */
        int up = d < -h || (d > 2 * h && !last) ? h / 2 : d < 0 ? 0 : h - 1;
        t = r;
        while (up-- > 0 && row_prev(b, &t))
            ;
        b->top = t.y;
        b->topx = t.x;
    }
    if (!cfg.wrap) {
        int v = col_on(b) ? b->cc : x_to_col(ln(b, b->c.y), b->c.x);
        if (v < b->left)
            b->left = v < w ? 0 : v - w / 3;
        else if (v >= b->left + w)
            b->left = v - w * 2 / 3;
    }
}

/* syntax states of the lines up to y */
static bool hl_on(const Buf *b) { return cfg.syntax && b->lang && color_mode != CM_NONE; }

static void hl_upto(Buf *b, int y)
{
    if (!hl_on(b) || !lang_states(b->lang))
        return;
    while (b->hlv <= y && b->hlv < b->n) {
        int i = b->hlv++;
        Line *l = ln(b, i);
        uint32_t st = (uint32_t)hl_line(b->lang, l->s, (int)l->len, i ? ln(b, i - 1)->st : 0, NULL) & 15u;
        if (i >= b->hld && i < b->hlmax && st == l->st)
            b->hlv = b->hlmax;
        l->st = st;
        b->hlmax = imax(b->hlmax, b->hlv);
    }
}

/* Finds the partner of the bracket at p.  Brackets in strings and comments do
 * not pair with brackets in code. */
static bool bracket_find(Buf *b, Pos p, int max, Pos *res)
{
    static const char PAIR[] = "()[]{}";
    static uint8_t at[HL_MAX + 1];
    const Line *l = ln(b, p.y);
    const char *q = p.x >= 0 && p.x < (int)l->len && l->s[p.x] ? strchr(PAIR, l->s[p.x]) : NULL;
    if (!q)
        return false;
    bool fwd = (q - PAIR) % 2 == 0;
    char c = *q, want = fwd ? q[1] : q[-1];
    int depth = 0, kind = -1;
    hl_upto(b, p.y);
    int st = p.y ? ln(b, p.y - 1)->st : 0;
    for (int y = p.y; y >= 0 && y < b->n && max > 0; y += fwd ? 1 : -1, max--) {
        l = ln(b, y);
        int n = (int)l->len;
        bool hl = hl_on(b) && n <= HL_MAX;
        if (hl) {
            int e = hl_line(b->lang, l->s, n, fwd ? st : y ? ln(b, y - 1)->st : 0, at);
            st = fwd ? e : st;
        }
        for (int i = y == p.y ? p.x : fwd ? 0 : n - 1; fwd ? i < n : i >= 0; i += fwd ? 1 : -1) {
            if (l->s[i] != c && l->s[i] != want)
                continue;
            int k = hl && (at[i] == H_COMMENT || at[i] == H_STRING);
            if (kind < 0)
                kind = k;
            else if (k != kind)
                continue;
            depth += l->s[i] == c ? 1 : -1;
            if (!depth) {
                *res = (Pos){y, i};
                return true;
            }
        }
    }
    return false;
}

/* the bracket at the cursor or just before it */
static bool bracket_at_cursor(Buf *b, int max, Pos *p, Pos *q)
{
    *p = b->c;
    if (bracket_find(b, *p, max, q))
        return true;
    p->x--;
    return bracket_find(b, *p, max, q);
}

/* search matches of one line, see section 12 */
static bool show_matches;
static int (*match)[2], nmatch;
static void line_matches(const Line *l);

static Pos  bracket[2];
static bool have_bracket;

/* Draws bytes x..e of line y.  `first`: the line was not the last one drawn. */
static void draw_row(const Buf *b, int y, int x, int e, bool last, int row, bool first)
{
    static uint8_t at[HL_MAX + 1];
    const Line *l = ln(b, y);
    int n = (int)l->len, x0 = text_x(b), w = text_w(b), v = 0, m = 0;
    bool hl = hl_on(b) && n <= HL_MAX;
    if (first) {
        if (hl)
            hl_line(b->lang, l->s, n, y ? ln(b, y - 1)->st : 0, at);
        nmatch = 0;
        if (show_matches)
            line_matches(l);
    }
    int trail = cfg.blanks ? n : 0; /* where the blanks at the end of the line start */
    while (trail > 0 && (l->s[trail - 1] == ' ' || l->s[trail - 1] == '\t'))
        trail--;
    int s0 = -1, s1 = -1, c0 = 0, c1 = 0;
    bool block = col_row(b, y, &c0, &c1);
    if (block) {
        s0 = row_x(l, 0, n, c0);
        s1 = row_x(l, 0, n, c1);
    } else if (has_sel(b)) {
        Pos s, t;
        sel_range(b, &s, &t);
        if (y >= s.y && y <= t.y) {
            s0 = y == s.y ? s.x : 0;
            s1 = y == t.y ? t.x : INT_MAX;
        }
    }
    for (int i = x; i < e && v < b->left + w;) {
        uint32_t c;
        int l1 = dec(l->s + i, n - i, &c), v2 = advance(c, v);
        bool sel = i >= s0 && i < s1;
        while (m < nmatch && match[m][1] <= i)
            m++;
        int a = hl ? at[i] : A_TEXT, special = A_CTRL;
        if (sel)
            a = special = A_SEL;
        else if (have_bracket && ((bracket[0].y == y && bracket[0].x == i) || (bracket[1].y == y && bracket[1].x == i)))
            a = A_BRACKET;
        else if (m < nmatch && match[m][0] <= i)
            a = special = A_MATCH;
        if (v2 == v) { /* combining mark */
            int sx = x0 + v - 1 - b->left;
            bool show = c >= 0x300 && !(c >= 0x200b && c <= 0x2064) && (c & ~15u) != 0xfe00 && c != 0xfeff;
            if (show && !ascii_only && v > b->left && sx < W && back[row * W + sx].w == 1 && !back[row * W + sx].mark)
                back[row * W + sx].mark = c;
        } else if (c == '\t' || v < b->left || v2 > b->left + w) {
            for (int k = imax(v, b->left); k < imin(v2, b->left + w); k++)
                put(x0 + k - b->left, row, ' ', a);
            if (cfg.blanks && c == '\t' && v >= b->left)
                put(x0 + v - b->left, row, glyph(0x2192, '>'), a == special ? a : i >= trail ? A_CTRL : A_NUM);
        } else if (cfg.blanks && ((c == ' ' && i >= trail) || c == 0xa0)) { /* 0xa0: no-break space */
            put(x0 + v - b->left, row, c == ' ' ? glyph(0xb7, '.') : glyph(0x2423, '_'), a == special ? a : A_CTRL);
        } else {
            put_char(x0 + v - b->left, row, c, a, special);
        }
        v = v2;
        i += l1;
    }
    if (block) { /* the part past the end of the line, and the cursor in each line */
        if (c0 == c1 && y != b->c.y) {
            int k = x0 + c0 - b->left;
            if (c0 >= b->left && c0 < b->left + w)
                back[row * W + k].at = A_SEL;
        }
        for (int k = imax(imax(v, c0), b->left); k < imin(c1, b->left + w); k++)
            put(x0 + k - b->left, row, ' ', A_SEL);
    } else if (last && s1 == INT_MAX && v >= b->left && v < b->left + w) /* the line break is selected too */
        put(x0 + v - b->left, row, ' ', A_SEL);
}

static int thumb_pos(int track, int pos, int max) { return max <= 0 ? 0 : (int)((int64_t)clamp(pos, 0, max) * (track - 1) / max); }

static void draw_status(const Buf *b, const char *hint)
{
    int at = message[0] && message_bad && !hint ? A_ERR : A_STATUS;
    fill(0, H - 1, W, 1, ' ', at);
    char r[128];
    int col = col_on(b) ? b->cc : x_to_col(ln(b, b->c.y), b->c.x);
    snprintf(r, sizeof r, "%s%s%s  %s  Line:%d  Col:%d ", b->latin1 ? "Latin-1  " : "", b->crlf ? "CRLF  " : "",
             recording ? "REC" : col_on(b) ? "COLUMN" : b->mark ? "MARK" : b->tail ? "FOLLOW" : "", overwrite ? "OVR" : "INS", b->c.y + 1, col + 1);
    int rw = (int)strlen(r), max = W - rw - 3;
    if (max < 24) {
        snprintf(r, sizeof r, "%d:%d ", b->c.y + 1, col + 1);
        rw = (int)strlen(r);
        max = W - rw - 3;
    }
    put_str(1, H - 1, hint ? hint : message[0] ? message : "F1=Help  Esc=Menu  ^S=Save  ^F=Find  ^Q=Exit", at, imax(max, 0));
    put(W - rw - 2, H - 1, glyph(0x2502, '|'), at);
    put_str(W - rw, H - 1, r, at, rw);
}

static const char *const MENU_TITLE[] = {"&File", "&Edit", "&Search", "&View", "&Tools", "&Options", "&Help"};

static int menu_x(int m)
{
    int x = 1;
    for (int i = 0; i < m; i++)
        x += (int)strlen(MENU_TITLE[i]) + 1;
    return x;
}

/* text with an & before its hot letter */
static int put_hot(int x, int y, const char *s, int at, int hot)
{
    int w = 0, n = (int)strlen(s);
    for (int i = 0; i < n;) {
        uint32_t c;
        bool h = s[i] == '&' && i + 1 < n;
        i += h;
        i += dec(s + i, n - i, &c);
        w += put_char(x + w, y, c, h ? hot : at, at);
    }
    return w;
}

static int hot_letter(const char *s)
{
    const char *p = s ? strchr(s, '&') : NULL;
    return p ? tolower((unsigned char)p[1]) : 0;
}

static void draw_window(Buf *b, bool act)
{
    static struct {
        const Buf *b;
        Pos top;
        int y, h, w;
        bool wrap;
    } last[2];
    scroll_to_cursor(b);
    int y0 = text_y(), h = text_h(), x0 = text_x(b), w = text_w(b), g = x0 - 1;
    bool lower = split_on() && geo;

    fill(0, y0 - 1, W, 1, glyph(0x2500, '-'), A_BORDER);
    put(0, y0 - 1, glyph(lower ? 0x251c : 0x250c, '+'), A_BORDER);
    put(W - 1, y0 - 1, glyph(lower ? 0x2524 : 0x2510, '+'), A_BORDER);
    char t[PATH_MAX + 64];
    snprintf(t, sizeof t, "%s%s%s", title_of(b), is_dirty(b) ? " *" : "", b->readonly ? " [read only]" : "");
    int tw = imin(str_width(t), W - 8);
    if (tw > 0) {
        int x = (W - tw) / 2, a = act ? A_TITLE : A_BORDER;
        put(x - 1, y0 - 1, ' ', a);
        put(x + tw, y0 - 1, ' ', a);
        put_path(x, y0 - 1, t, a, tw);
    }
    if (nbuf > 1) {
        int i = 0;
        while (i < nbuf - 1 && bufs[i] != b)
            i++;
        snprintf(t, sizeof t, " %d/%d ", i + 1, nbuf);
        put_str(W - 2 - (int)strlen(t), y0 - 1, t, A_BORDER, 12);
    }

    if (cfg.marks)
        hunks_update(b, false);
    have_bracket = act && bracket_at_cursor(b, 2000, &bracket[0], &bracket[1]);
    Pos r = {b->top, b->topx}, c = cursor_row(b);
    int cy = -1;
    bool more = true;
    for (int k = 0; k < h; k++) {
        put(0, y0 + k, glyph(0x2502, '|'), A_BORDER);
        if (!more)
            continue;
        const Line *l = ln(b, r.y);
        int e = row_end(b, l, r.x), m = cfg.marks && b->nhunk ? line_mark(b, r.y) : 0;
        if (m && (m != '-' || !r.x))
            put(0, y0 + k, (uint32_t)m, m == '+' ? A_MADD : m == '-' ? A_MDEL : A_MCHG);
        if (!r.x && b->nbm && mark_at(b, r.y)) /* the color still tells if the line has changed */
            put(0, y0 + k, glyph(0x25a0, 'o'), !m ? A_TITLE : m == '+' ? A_MADD : m == '-' ? A_MDEL : A_MCHG);
        if (g && !r.x) {
            snprintf(t, sizeof t, "%*d", (g - 1) & 15, r.y + 1);
            put_str(1, y0 + k, t, A_NUM, g);
        }
        hl_upto(b, r.y);
        draw_row(b, r.y, r.x, e < 0 ? (int)l->len : e, e < 0, y0 + k, !k || !r.x);
        if (!pos_cmp(r, c))
            cy = k;
        more = row_next(b, &r);
    }

    if (h >= 4) {
        fill(W - 1, y0, 1, h, glyph(0x2591, ':'), A_BAR);
        put(W - 1, y0, glyph(0x2191, '^'), A_BAR);
        put(W - 1, y0 + h - 1, glyph(0x2193, 'v'), A_BAR);
        put(W - 1, y0 + 1 + thumb_pos(h - 2, b->top, cfg.wrap ? b->n - 1 : b->n - h), glyph(0x2588, '#'), A_THUMB);
    }
    if (act) {
        int cx = (col_on(b) ? b->cc : row_col(ln(b, c.y), c.x, b->c.x)) - b->left;
        if (cfg.wrap)
            cx = imin(cx, w - 1);
        curx = -1;
        if (cx >= 0 && cx < w && cy >= 0) {
            curx = x0 + cx;
            cury = y0 + cy;
        }
    }

    Pos top = {b->top, b->topx};
    if (last[geo].b == b && last[geo].y == y0 && last[geo].h == h && last[geo].w == w && last[geo].wrap == cfg.wrap &&
        last[geo].top.y < b->n) {
        scroll_hint[geo].top = y0;
        scroll_hint[geo].bot = y0 + h - 1;
        scroll_hint[geo].by += row_distance(b, last[geo].top, top, h);
    } else {
        scroll_hint[geo].by = 0;
    }
    last[geo].b = b;
    last[geo].top = top;
    last[geo].y = y0, last[geo].h = h, last[geo].w = w;
    last[geo].wrap = cfg.wrap;
}

static bool search_prepare(void);

static void draw_all(int menu, const char *hint)
{
    Buf *b = cur();
    bool keep = show_matches;
    for (int i = 0; i < W * H; i++)
        back[i] = (Cell){' ', 0, A_TEXT, 1};
    show_matches = show_matches && search_prepare();
    if (split_on()) { /* the other window: borrow the Buf for its view */
        View v = view_get(other_buf);
        view_set(other_buf, other);
        geo = !active;
        draw_window(other_buf, false);
        geo = active;
        other = view_get(other_buf);
        view_set(other_buf, v);
    }
    draw_window(b, true);
    show_matches = keep;
    if (menu >= 0)
        curx = -1;

    fill(0, 0, W, 1, ' ', A_MENU);
    for (int i = 0; i < LEN(MENU_TITLE); i++) {
        int x = menu_x(i);
        bool on = i == menu;
        if (on)
            fill(x, 0, (int)strlen(MENU_TITLE[i]) + 1, 1, ' ', A_MSEL);
        put_hot(x + 1, 0, MENU_TITLE[i], on ? A_MSEL : A_MENU, on ? A_MSELHOT : A_MHOT);
    }
    put(0, H - 2, glyph(0x2514, '+'), A_BORDER);
    put(W - 1, H - 2, glyph(0x2518, '+'), A_BORDER);
    if (W > 12) {
        fill(1, H - 2, W - 2, 1, glyph(0x2591, ':'), A_BAR);
        put(1, H - 2, glyph(0x2190, '<'), A_BAR);
        put(W - 2, H - 2, glyph(0x2192, '>'), A_BAR);
        put(2 + thumb_pos(W - 4, b->left, imax(256, b->left + text_w(b))), H - 2, glyph(0x2588, '#'), A_THUMB);
    }
    draw_status(b, hint);
}

static void shadow(int x, int y, int w, int h)
{
    for (int j = y + 1; j <= y + h; j++)
        for (int i = j == y + h ? x + 2 : x + w; i < x + w + 2; i++)
            if (i >= 0 && i < W && j >= 0 && j < H - 1) /* keep the status line readable */
                back[j * W + i].at = A_SHADOW;
}

static void draw_box(int x, int y, int w, int h, int at, const char *title)
{
    uint32_t hz = glyph(0x2500, '-'), vt = glyph(0x2502, '|');
    fill(x, y, w, h, ' ', at);
    fill(x, y, w, 1, hz, at);
    fill(x, y + h - 1, w, 1, hz, at);
    fill(x, y, 1, h, vt, at);
    fill(x + w - 1, y, 1, h, vt, at);
    put(x, y, glyph(0x250c, '+'), at);
    put(x + w - 1, y, glyph(0x2510, '+'), at);
    put(x, y + h - 1, glyph(0x2514, '+'), at);
    put(x + w - 1, y + h - 1, glyph(0x2518, '+'), at);
    shadow(x, y, w, h);
    if (title) {
        int tw = imin(str_width(title), w - 4);
        int tx = x + (w - tw) / 2;
        put(tx - 1, y, ' ', at);
        put(tx + tw, y, ' ', at);
        put_str(tx, y, title, at, tw);
    }
}

/* ---- 11 dialogs ------------------------------------------------------- */

typedef struct {
    char s[PATH_MAX];
    int  n, cur, off;
    bool all; /* everything is selected: typing replaces it */
} Field;

static void field_set(Field *f, const char *s)
{
    snprintf(f->s, sizeof f->s, "%s", s);
    f->n = f->cur = (int)strlen(f->s);
    f->off = 0;
    f->all = f->n > 0;
}

static void field_insert(Field *f, const char *s, int n)
{
    if (f->all)
        f->n = f->cur = 0;
    f->all = false;
    if (f->n + n >= (int)sizeof f->s)
        return;
    memmove(f->s + f->cur + n, f->s + f->cur, (size_t)(f->n - f->cur));
    memcpy(f->s + f->cur, s, (size_t)n);
    f->n += n;
    f->cur += n;
    f->s[f->n] = 0;
}

static void field_erase(Field *f, int a, int b)
{
    memmove(f->s + a, f->s + b, (size_t)(f->n - b));
    f->n -= b - a;
    f->cur = a;
    f->s[f->n] = 0;
}

static Str clip; /* the editor's own clipboard */
static int clip_cols; /* the width of a block that was copied, 0: ordinary text */

/* returns true if the key was used */
static bool field_key(Field *f, const Ev *e)
{
    if (e->mod & ALT)
        return false;
    bool was_all = f->all;
    if (e->key != K_RESIZE && e->key != K_MOUSE)
        f->all = false;
    switch (e->key) {
    case K_LEFT: f->cur = was_all ? 0 : prev_char(f->s, f->cur); return true;
    case K_RIGHT: f->cur = was_all ? f->n : next_char(f->s, f->n, f->cur); return true;
    case K_HOME: f->cur = 0; return true;
    case K_END: f->cur = f->n; return true;
    case K_BS:
        if (was_all)
            field_erase(f, 0, f->n);
        else if (f->cur)
            field_erase(f, prev_char(f->s, f->cur), f->cur);
        return true;
    case K_DEL:
        if (was_all)
            field_erase(f, 0, f->n);
        else if (f->cur < f->n)
            field_erase(f, f->cur, next_char(f->s, f->n, f->cur));
        return true;
    case CT('a'): f->all = f->n > 0; return true;
    case CT('v'):
    case K_PASTE: {
        const Str *p = e->key == K_PASTE ? &paste : &clip;
        int n = 0;
        while (n < (int)p->n && n < 1000 && (unsigned char)p->s[n] >= 32)
            n++;
        f->all = was_all;
        if (n)
            field_insert(f, p->s, n);
        return true;
    }
    default: break;
    }
    if (e->key >= 32 && e->key < K_NONE) {
        char u[4];
        int n = enc((uint32_t)e->key, u);
        f->all = was_all;
        field_insert(f, u, n);
        return true;
    }
    f->all = was_all;
    return false;
}

static void field_draw(Field *f, int x, int y, int w, bool focus)
{
    if (f->off > f->cur)
        f->off = f->cur;
    int cx;
    for (;;) { /* scroll so that the cursor fits */
        cx = 0;
        for (int i = f->off; i < f->cur;) {
            uint32_t c;
            i += dec(f->s + i, f->n - i, &c);
            cx += cwidth(c);
        }
        if (cx < w)
            break;
        f->off = next_char(f->s, f->n, f->off);
    }
    fill(x, y, w, 1, ' ', A_FIELD);
    put_str(x, y, f->s + f->off, focus && f->all ? A_FSEL : A_FIELD, w);
    if (focus) {
        curx = x + cx < W ? x + cx : -1;
        cury = y;
    }
}

static int button_draw(int x, int y, const char *label, bool focus)
{
    int at = focus ? A_BTNF : A_BTN;
    int w = put_str(x, y, focus ? "> " : "< ", at, 2);
    w += put_hot(x + w, y, label, at, focus ? A_BTNF : A_DLGHOT);
    return w + put_str(x + w, y, focus ? " <" : " >", at, 2);
}

static int button_width(const char *label) { return (int)strlen(label) + 4 - (strchr(label, '&') != NULL); }

enum { I_LABEL, I_FIELD, I_CHECK, I_BUTTON };

typedef struct {
    int         type, x, y, w;
    const char *label;
    Field      *field;
    bool       *check;
    int         ret;
} Item;

/* Runs a dialog and returns the ret of the chosen button, or -1.  Enter
 * chooses the focused button, or the first one from any other item. */
static int run_form(const char *title, int w, int h, Item *it, int n, int focus, bool low)
{
    Ev e;
    bool letters = true;
    int def = -1;
    for (int i = n - 1; i >= 0; i--) {
        letters = letters && it[i].type != I_FIELD;
        if (it[i].type == I_BUTTON)
            def = i;
    }
    for (;;) {
        int x = imax((W - w) / 2, 0), y = low ? imax(H - h - 2, 0) : imax((H - h) / 2, 0);
        if (!input_pending()) {
            draw_all(-1, NULL);
            curx = -1;
            draw_box(x, y, w, h, A_DLG, title);
            for (int i = 0; i < n; i++) {
                int ix = x + it[i].x, iy = y + it[i].y;
                if (it[i].type == I_LABEL)
                    put_str(ix, iy, it[i].label, A_DLG, w - it[i].x - 1);
                else if (it[i].type == I_FIELD) {
                    put_hot(ix, iy, it[i].label, A_DLG, A_DLGHOT);
                    int lw = (int)strlen(it[i].label) - (strchr(it[i].label, '&') != NULL);
                    field_draw(it[i].field, ix + lw, iy, it[i].w - lw, i == focus);
                } else if (it[i].type == I_CHECK) {
                    put_str(ix, iy, *it[i].check ? "[x] " : "[ ] ", A_DLG, 4);
                    put_hot(ix + 4, iy, it[i].label, A_DLG, A_DLGHOT);
                    if (i == focus)
                        curx = ix + 1, cury = iy;
                } else {
                    button_draw(ix, iy, it[i].label, i == focus);
                }
            }
            screen_flush();
        }
        get_event(&e);
        Item *f = &it[focus];
        if (e.key == K_ESC || e.key == CT('c') || e.key == CT('q'))
            return -1;
        if (e.key == K_MOUSE) {
            if (e.m != M_DOWN)
                continue;
            for (int i = 0; i < n; i++) {
                int iw = it[i].type == I_BUTTON ? button_width(it[i].label)
                         : it[i].type == I_CHECK ? (int)strlen(it[i].label) + 4 : it[i].w;
                if (it[i].type == I_LABEL || e.my != y + it[i].y || e.mx < x + it[i].x || e.mx >= x + it[i].x + iw)
                    continue;
                focus = i;
                if (it[i].type == I_BUTTON)
                    return it[i].ret;
                if (it[i].type == I_CHECK)
                    *it[i].check = !*it[i].check;
            }
            continue;
        }
        if (e.key == K_ENTER)
            return it[f->type == I_BUTTON ? focus : def].ret;
        if (f->type == I_FIELD && field_key(f->field, &e))
            continue;
        int d = 0;
        if (e.key == 9 || e.key == K_DOWN || e.key == K_RIGHT)
            d = 1;
        else if (e.key == K_BTAB || e.key == K_UP || e.key == K_LEFT)
            d = -1;
        if (d) {
            do
                focus = (focus + d + n) % n;
            while (it[focus].type == I_LABEL);
            if (it[focus].type == I_FIELD)
                it[focus].field->all = it[focus].field->n > 0;
            continue;
        }
        if (e.key == ' ' && f->type == I_CHECK)
            *f->check = !*f->check;
        else if (e.key == ' ' && f->type == I_BUTTON)
            return f->ret;
        else if ((e.mod & ALT) || (letters && e.key < 128)) {
            for (int i = 0; i < n; i++)
                if (it[i].type != I_LABEL && hot_letter(it[i].label) == tolower(e.key & 127)) {
                    focus = i;
                    if (it[i].type == I_BUTTON)
                        return it[i].ret;
                    if (it[i].type == I_CHECK)
                        *it[i].check = !*it[i].check;
                    break;
                }
        }
    }
}

/* Text (lines separated by \n) and up to four buttons; returns the index. */
static int ask(const char *title, const char *text, bool low, const char *b0, const char *b1, const char *b2,
               const char *b3)
{
    const char *bt[4] = {b0, b1, b2, b3};
    char t[1024], *save = NULL;
    Item it[12];
    int n = 0, w = str_width(title) + 6, bw = 0, nb = 0;
    snprintf(t, sizeof t, "%s", text);
    for (char *l = strtok_r(t, "\n", &save); l && n < 8; l = strtok_r(NULL, "\n", &save)) {
        it[n] = (Item){I_LABEL, 3, 2 + n, 0, l, NULL, NULL, 0};
        w = imax(w, str_width(l) + 6);
        n++;
    }
    int lines = n;
    for (; nb < 4 && bt[nb]; nb++)
        bw += button_width(bt[nb]) + 2;
    w = imin(imax(w, bw + 4), W);
    int x = (w - bw + 2) / 2;
    for (int i = 0; i < nb; i++) {
        it[n++] = (Item){I_BUTTON, x, lines + 3, 0, bt[i], NULL, NULL, i};
        x += button_width(bt[i]) + 2;
    }
    return run_form(title, w, lines + 5, it, n, lines, low);
}

/* scrollable text */
static void show_text(const char *title, const char *const *line, int n, int w)
{
    int top = 0;
    Ev e;
    for (;;) {
        int h = imin(n + 5, H - 2), rows = imax(h - 5, 1);
        int x = imax((W - w) / 2, 0), y = imax((H - h) / 2, 0);
        top = clamp(top, 0, n - rows);
        if (!input_pending()) {
            draw_all(-1, NULL);
            draw_box(x, y, w, h, A_DLG, title);
            for (int i = 0; i < rows && top + i < n; i++)
                put_str(x + 3, y + 2 + i, line[top + i], line[top + i][0] == ' ' ? A_DLG : A_DLGHOT, w - 5);
            button_draw(x + w / 2 - 4, y + h - 2, "&Close", true);
            if (rows < n)
                put_str(x + 3, y + h - 2, "More: arrow keys", A_DLG, w / 2 - 8);
            curx = -1;
            screen_flush();
        }
        get_event(&e);
        if (e.key == K_UP || (e.key == K_MOUSE && e.m == M_WHEELUP))
            top--;
        else if (e.key == K_DOWN || (e.key == K_MOUSE && e.m == M_WHEELDOWN))
            top++;
        else if (e.key == K_PGUP)
            top -= rows;
        else if (e.key == K_PGDN)
            top += rows;
        else if (e.key == K_RESIZE || (e.key == K_MOUSE && e.m != M_DOWN))
            continue;
        else
            return;
    }
}

/* the file list of Open and Save As */
typedef struct {
    char *name;
    bool  dir;
    off_t size;
} Entry;

typedef struct {
    Entry *e;
    int    n, cap;
} Dir;

static int entry_cmp(const void *pa, const void *pb)
{
    const Entry *a = pa, *b = pb;
    if (a->dir != b->dir)
        return a->dir ? -1 : 1;
    bool ha = a->name[0] == '.' && strcmp(a->name, ".."), hb = b->name[0] == '.' && strcmp(b->name, "..");
    if (ha != hb) /* hidden files last */
        return ha ? 1 : -1;
    int c = strcasecmp(a->name, b->name);
    return c ? c : strcmp(a->name, b->name);
}

static void dir_free(Dir *d)
{
    for (int i = 0; i < d->n; i++)
        free(d->e[i].name);
    free(d->e);
    *d = (Dir){0};
}

static bool dir_read(const char *path, Dir *d)
{
    DIR *h = opendir(path);
    if (!h)
        return false;
    dir_free(d);
    struct dirent *de;
    while ((de = readdir(h))) {
        if (!strcmp(de->d_name, ".") || (!strcmp(de->d_name, "..") && !strcmp(path, "/")))
            continue;
        struct stat st = {0};
        fstatat(dirfd(h), de->d_name, &st, 0);
        if (st.st_mode && !S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))
            continue;
        if (d->n == d->cap) {
            d->cap = d->cap * 2 + 64;
            d->e = xrealloc(d->e, (size_t)d->cap * sizeof *d->e);
        }
        d->e[d->n++] = (Entry){xstrdup(de->d_name), S_ISDIR(st.st_mode), st.st_size};
    }
    closedir(h);
    if (d->n)
        qsort(d->e, (size_t)d->n, sizeof *d->e, entry_cmp);
    return true;
}

/* directory + name -> path; understands ~ and absolute names */
static void path_join(char *o, size_t cap, const char *dir, const char *name)
{
    const char *home = getenv("HOME");
    int n;
    if (name[0] == '~' && (name[1] == '/' || !name[1]) && home)
        n = snprintf(o, cap, "%s%s", home, name + 1);
    else if (name[0] == '/')
        n = snprintf(o, cap, "%s", name);
    else
        n = snprintf(o, cap, "%s%s%s", dir, !strcmp(dir, "/") ? "" : "/", name);
    if (n < 0 || (size_t)n >= cap) /* too long: never use a part of it */
        o[0] = 0;
}

static void size_text(char *o, size_t cap, off_t n)
{
    if (n < 10000)
        snprintf(o, cap, "%d", (int)n);
    else if (n < (off_t)10000 << 10)
        snprintf(o, cap, "%dK", (int)(n >> 10));
    else
        snprintf(o, cap, "%lldM", (long long)(n >> 20));
}

static bool file_dialog(bool save, const char *start, const char *name, char *res, size_t cap)
{
    static char dir[PATH_MAX];
    static Field f;
    char t[PATH_MAX];
    Dir d = {0};
    int *show = NULL, nshow = 0, sel = 0, top = 0, focus = 0; /* focus: 0 name, 1 OK, 2 Cancel */
    bool moved = false, fresh = true, ok = false;
    Ev e;
    if (start && *start) {
        char *r = realpath(start, NULL);
        snprintf(dir, sizeof dir, "%s", r ? r : start);
        free(r);
    }
    if (!dir[0] && !getcwd(dir, sizeof dir))
        strcpy(dir, "/");
    field_set(&f, name ? name : "");
    if (!dir_read(dir, &d) && (strcpy(dir, "/"), !dir_read(dir, &d)))
        return false;
    for (;;) {
        if (fresh) { /* the entries that contain the typed text */
            fresh = false;
            show = xrealloc(show, (size_t)(d.n + 1) * sizeof *show);
            nshow = 0;
            bool filter = !save && f.n && !f.all && !strchr(f.s, '/') && f.s[0] != '~';
            for (int i = 0; i < d.n; i++)
                if (!filter || strcasestr(d.e[i].name, f.s))
                    show[nshow++] = i;
            sel = top = 0;
        }
        int w = imin(W - 2, 66), h = imin(H - 2, 22), rows = imax(h - 8, 1);
        int x = (W - w) / 2, y = imax((H - h) / 2, 0);
        sel = clamp(sel, 0, nshow - 1);
        top = clamp(top, sel - rows + 1, sel);
        const char *okb = save ? "&Save" : "&Open";
        int bx = x + w - 2 - button_width(okb) - button_width("&Cancel") - 2, by = y + h - 2;
        if (!input_pending()) {
            draw_all(-1, NULL);
            curx = -1;
            draw_box(x, y, w, h, A_DLG, save ? "Save As" : "Open");
            put_str(x + 2, y + 1, "File name:", A_DLG, w - 4);
            field_draw(&f, x + 13, y + 1, imax(w - 15, 1), focus == 0);
            put_str(x + 2, y + 2, "Directory:", A_DLG, w - 4);
            put_path(x + 13, y + 2, dir, A_DLG, w - 15);
            fill(x + 1, y + 3, w - 2, 1, glyph(0x2500, '-'), A_DLG);
            for (int r = 0; r < rows && top + r < nshow; r++) {
                const Entry *en = &d.e[show[top + r]];
                bool on = top + r == sel && (moved || !save);
                int at = on ? A_LSEL : en->dir ? A_LDIR : A_LIST;
                fill(x + 2, y + 4 + r, w - 4, 1, ' ', at);
                int k = put_str(x + 3, y + 4 + r, en->name, at, w - 16);
                if (en->dir) {
                    put(x + 3 + k, y + 4 + r, '/', at);
                } else {
                    size_text(t, sizeof t, en->size);
                    put_str(x + w - 3 - (int)strlen(t), y + 4 + r, t, at, 10);
                }
            }
            if (!nshow)
                put_str(x + 3, y + 4, "(no matching files)", A_MOFF, w - 6);
            if (nshow > rows) {
                fill(x + w - 1, y + 4, 1, rows, glyph(0x2591, ':'), A_DLG);
                put(x + w - 1, y + 4 + thumb_pos(rows, sel, nshow - 1), glyph(0x2588, '#'), A_DLG);
            }
            fill(x + 1, by - 1, w - 2, 1, glyph(0x2500, '-'), A_DLG);
            put_str(x + 2, by, save ? "Type a name" : "Type to search, arrows to choose", A_DLG, bx - x - 3);
            button_draw(bx, by, okb, focus == 1);
            button_draw(bx + button_width(okb) + 2, by, "&Cancel", focus == 2);
            screen_flush();
        }
        get_event(&e);
        bool go = false;
        if (e.key == K_ESC || e.key == CT('c') || e.key == CT('q') || (e.key == 'c' && (e.mod & ALT)))
            break;
        if (e.key == K_MOUSE) {
            if (e.m == M_WHEELUP || e.m == M_WHEELDOWN) {
                sel = clamp(sel + (e.m == M_WHEELUP ? -3 : 3), 0, nshow - 1);
                moved = true;
            } else if (e.m == M_DOWN && e.my >= y + 4 && e.my < y + 4 + rows && e.mx > x && e.mx < x + w - 1 &&
                       top + e.my - y - 4 < nshow) {
                sel = top + e.my - y - 4;
                moved = true;
                focus = 0;
                if (e.clicks >= 2)
                    go = true;
                else if (save && !d.e[show[sel]].dir)
                    field_set(&f, d.e[show[sel]].name);
            } else if (e.m == M_DOWN && e.my == by && e.mx >= bx) {
                if (e.mx < bx + button_width(okb))
                    go = true;
                else if (e.mx >= bx + button_width(okb) + 2 && e.mx < x + w - 2)
                    break;
            }
        } else if (e.key == K_UP || e.key == K_DOWN || e.key == K_PGUP || e.key == K_PGDN) {
            int step = e.key == K_UP ? -1 : e.key == K_DOWN ? 1 : e.key == K_PGUP ? -rows : rows;
            if (moved || !save || step < 0)
                sel = clamp(sel + step, 0, nshow - 1);
            moved = nshow > 0;
            focus = 0;
            if (save && moved && !d.e[show[sel]].dir)
                field_set(&f, d.e[show[sel]].name);
        } else if (e.key == 9 || e.key == K_BTAB) {
            focus = (focus + (e.key == 9 ? 1 : 2)) % 3;
        } else if (e.key == K_ENTER || (focus && e.key == ' ') || (e.key == hot_letter(okb) && (e.mod & ALT))) {
            if (focus == 2 && e.key != hot_letter(okb))
                break;
            go = true;
        } else if (focus && (e.key == K_LEFT || e.key == K_RIGHT)) {
            focus = 3 - focus;
        } else if (focus == 0) {
            int n0 = f.n;
            if (field_key(&f, &e) && (f.n != n0 || e.key >= 32) && e.key != K_LEFT && e.key != K_RIGHT &&
                e.key != K_HOME && e.key != K_END) {
                moved = false;
                fresh = true;
            }
        }
        if (!go)
            continue;

        const Entry *en = nshow ? &d.e[show[sel]] : NULL;
        struct stat st;
        bool use_list = en && moved && (!save || en->dir);
        if (!use_list && f.n) {
            path_join(t, sizeof t, dir, f.s);
            if (stat(t, &st) == 0) {
                if (!S_ISDIR(st.st_mode)) {
                    ok = true;
                    break;
                }
            } else if (save) {
                ok = true;
                break;
            } else if (en && !strchr(f.s, '/') && !f.all) {
                use_list = true; /* the first match of the typed text */
            } else {
                char q[600];
                snprintf(q, sizeof q, "%.500s\ndoes not exist. Create a new file?", t);
                if (ask("Open", q, false, "&Create", "&Cancel", NULL, NULL) == 0) {
                    ok = true;
                    break;
                }
                continue;
            }
        } else if (!use_list && en && !save) {
            use_list = true;
        }
        if (use_list) {
            path_join(t, sizeof t, dir, en->name);
            if (!en->dir) {
                ok = true;
                break;
            }
        } else if (!f.n) {
            continue;
        }
        char *r = realpath(t, NULL); /* go into a directory */
        if (r && strlen(r) < sizeof dir && dir_read(r, &d)) {
            strcpy(dir, r);
            if (!save || !use_list)
                field_set(&f, "");
            moved = false;
            fresh = true;
        } else {
            ask("Open", "Cannot open this directory.", false, "&OK", NULL, NULL, NULL);
        }
        free(r);
    }
    dir_free(&d);
    free(show);
    if (ok)
        snprintf(res, cap, "%s", t);
    return ok;
}

/* ---- 12 search -------------------------------------------------------- */

static Field f_find, f_with;
static bool  opt_case, opt_word, opt_regex;

/* Lower case for ASCII, Latin, Greek and Cyrillic.  The length of the text
 * stays the same, so that offsets in the result fit the original. */
static void fold(char *o, const char *s, int n)
{
    for (int i = 0; i < n;) {
        uint64_t v[4];
        if (n - i >= 32 && (memcpy(v, s + i, 32), !((v[0] | v[1] | v[2] | v[3]) & 0x8080808080808080ull))) {
            for (int k = 0; k < 32; k++) { /* the compiler makes this fast */
                unsigned char a = ((unsigned char *)v)[k];
                ((unsigned char *)v)[k] = (unsigned char)(a + ((unsigned char)(a - 'A') < 26 ? 32 : 0));
            }
            memcpy(o + i, v, 32);
            i += 32;
            continue;
        }
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            o[i++] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
            continue;
        }
        uint32_t u;
        int l = dec(s + i, n - i, &u);
        if (l == 2) {
            if ((u >= 0xc0 && u <= 0xde && u != 0xd7) || (u >= 0x391 && u <= 0x3a9) || (u >= 0x410 && u <= 0x42f))
                u += 0x20;
            else if (u >= 0x400 && u <= 0x40f)
                u += 0x50;
            else if ((u >= 0x100 && u <= 0x12f) || (u >= 0x132 && u <= 0x137) || (u >= 0x14a && u <= 0x177))
                u |= 1;
            else if ((u >= 0x139 && u <= 0x148) || (u >= 0x179 && u <= 0x17e))
                u += u & 1;
            enc(u, o + i);
        } else {
            memcpy(o + i, s + i, (size_t)l);
        }
        i += l;
    }
}

/* The prepared search text.  Regular expressions are compiled twice: bytes are
 * enough for lines of plain ASCII and several times faster than UTF-8. */
static char     needle[PATH_MAX];
static int      nneedle;
static Str      folded;
static regex_t  rx[2];
static bool     rx_ok[2], rx_utf8; /* rx_utf8: the present line needs rx[1] */
static char     rx_error[100];
static locale_t utf8_locale;

/* \d and \t are missing from POSIX expressions */
static void regex_translate(char *o, size_t cap, const char *s)
{
    size_t n = 0;
    for (bool set = false; *s && n + 8 < cap; s++) {
        if (*s == '\\' && s[1] && !set) {
            s++;
            if (*s == 'd' || *s == 'D')
                n += (size_t)snprintf(o + n, cap - n, "[%s0-9]", *s == 'D' ? "^" : "");
            else if (*s == 't')
                o[n++] = '\t';
            else
                o[n++] = '\\', o[n++] = *s;
            continue;
        }
        if (*s == '[' && !set) {
            set = true;
            o[n++] = *s;
            if (s[1] == '^')
                o[n++] = *++s;
            if (s[1] == ']')
                o[n++] = *++s;
            continue;
        }
        set = set && *s != ']';
        o[n++] = *s;
    }
    o[n] = 0;
}

static bool regex_prepare(void)
{
    static char key[PATH_MAX + 1], t[PATH_MAX * 2];
    static bool tried;
    char mode = opt_case ? 'C' : 'c';
    if (key[0] == mode && !strcmp(key + 1, f_find.s))
        return rx_ok[0];
    key[0] = mode;
    memcpy(key + 1, f_find.s, (size_t)f_find.n + 1);
    for (int i = 0; i < 2; i++)
        if (rx_ok[i])
            regfree(&rx[i]);
    rx_ok[0] = rx_ok[1] = false;
    if (!tried) {
        static const char *const L[] = {"C.UTF-8", "en_US.UTF-8", ""};
        tried = true;
        for (int i = 0; i < LEN(L) && !utf8_locale; i++) {
            utf8_locale = newlocale(LC_CTYPE_MASK, L[i], (locale_t)0);
            if (!utf8_locale)
                continue;
            /* nl_langinfo_l() gives a wrong answer in a static program */
            wchar_t u = 0;
            mbstate_t st = {0};
            locale_t old = uselocale(utf8_locale);
            bool ok = mbrtowc(&u, "\xc3\xa4", 2, &st) == 2 && u == 0xe4;
            uselocale(old);
            if (!ok) {
                freelocale(utf8_locale);
                utf8_locale = (locale_t)0;
            }
        }
    }
    int flags = REG_EXTENDED | (opt_case ? 0 : REG_ICASE);
    regex_translate(t, sizeof t, f_find.s);
    int e = regcomp(&rx[0], t, flags);
    rx_ok[0] = e == 0;
    if (e)
        regerror(e, &rx[0], rx_error, sizeof rx_error);
    else if (utf8_locale) {
        locale_t old = uselocale(utf8_locale);
        rx_ok[1] = regcomp(&rx[1], t, flags) == 0;
        uselocale(old);
    }
    return rx_ok[0];
}

/* false: there is nothing to look for, or the expression is not valid */
static bool search_prepare(void)
{
    nneedle = f_find.n;
    if (!nneedle)
        return false;
    if (opt_regex)
        return regex_prepare();
    if (opt_case)
        memcpy(needle, f_find.s, (size_t)f_find.n);
    else
        fold(needle, f_find.s, f_find.n);
    return true;
}

/* the text of a line in the form that next_match() wants */
static const char *line_text(const Line *l)
{
    if (!l->len)
        return "";
    if (opt_regex) {
        rx_utf8 = false;
        for (uint32_t i = 0; i < l->len && !rx_utf8; i++)
            rx_utf8 = l->s[i] & 0x80;
        rx_utf8 = rx_utf8 && rx_ok[1];
    } else if (opt_case) {
        return l->s;
    }
    if (folded.cap <= l->len) {
        folded.cap = (size_t)l->len * 2 + 1;
        folded.s = xrealloc(folded.s, folded.cap);
    }
    if (opt_regex) { /* regexec() wants a 0 at the end */
        memcpy(folded.s, l->s, l->len);
        folded.s[l->len] = 0;
    } else {
        fold(folded.s, l->s, (int)l->len);
    }
    return folded.s;
}

/* Finds the next match that starts at or after `from`; -1: none.  Empty
 * matches of an expression are skipped.  sub: 10 places for groups, or NULL. */
static int next_match(const char *s, int n, int from, int *len, regmatch_t *sub)
{
    while (from < n) {
        int i, e;
        if (opt_regex) {
            regmatch_t own[10], *m = sub ? sub : own;
            m[0].rm_so = from;
            m[0].rm_eo = n;
            locale_t old = rx_utf8 ? uselocale(utf8_locale) : (locale_t)0;
            int r = regexec(&rx[rx_utf8], s, 10, m, REG_STARTEND);
            if (rx_utf8)
                uselocale(old);
            if (r)
                return -1;
            i = (int)m[0].rm_so;
            e = (int)m[0].rm_eo;
            if (e == i) {
                from = next_char(s, n, i);
                continue;
            }
            while (i > 0 && (s[i] & 0xc0) == 0x80) /* whole characters only */
                i--;
            while (e < n && (s[e] & 0xc0) == 0x80)
                e++;
        } else {
            const char *q = from + nneedle <= n ? memmem(s + from, (size_t)(n - from), needle, (size_t)nneedle) : NULL;
            if (!q)
                return -1;
            i = (int)(q - s);
            e = i + nneedle;
        }
        if (!opt_word || ((i == 0 || !is_word(s[i - 1])) && (e == n || !is_word(s[e])))) {
            *len = e - i;
            return i;
        }
        from = next_char(s, n, i);
    }
    return -1;
}

/* for drawing: the matches of one line go to match[] */
static void line_matches(const Line *l)
{
    static int cap;
    const char *s = line_text(l);
    int len;
    for (int i = next_match(s, (int)l->len, 0, &len, NULL); i >= 0 && nmatch < 10000;
         i = next_match(s, (int)l->len, i + len, &len, NULL)) {
        if (nmatch == cap)
            match = xrealloc(match, (size_t)(cap = cap * 2 + 64) * sizeof *match);
        match[nmatch][0] = i;
        match[nmatch++][1] = i + len;
    }
}

/* Finds from p; *wrapped is set if the search went past the end. */
static bool find_text(const Buf *b, Pos p, bool backward, Pos *res, int *len, bool *wrapped)
{
    *wrapped = false;
    if (!search_prepare())
        return false;
    for (int k = 0; k <= b->n; k++) {
        int y = backward ? (p.y - k + 2 * b->n) % b->n : (p.y + k) % b->n, n, at = -1;
        const Line *l = ln(b, y);
        if (!l->len || (!opt_regex && (int)l->len < nneedle))
            continue;
        const char *s = line_text(l);
        if (!backward) {
            at = next_match(s, (int)l->len, k ? 0 : p.x, len, NULL);
        } else {
            for (int i = next_match(s, (int)l->len, 0, &n, NULL); i >= 0 && (k || i < p.x);
                 i = next_match(s, (int)l->len, i + n, &n, NULL)) {
                at = i;
                *len = n;
            }
        }
        if (at >= 0) {
            *res = (Pos){y, at};
            *wrapped = k == b->n || (backward ? y > p.y : y < p.y);
            return true;
        }
    }
    return false;
}

/* "Match 3 of 17"; gives up if the file is so large that it takes long */
static bool count_matches(const Buf *b, Pos at, int *idx, int *total)
{
    int64_t end = now_ms() + 150;
    *idx = *total = 0;
    for (int y = 0; y < b->n; y++) {
        const Line *l = ln(b, y);
        if ((y & 255) == 255 && now_ms() > end)
            return false;
        if (!l->len || (!opt_regex && (int)l->len < nneedle))
            continue;
        const char *s = line_text(l);
        int len;
        for (int i = next_match(s, (int)l->len, 0, &len, NULL); i >= 0; i = next_match(s, (int)l->len, i + len, &len, NULL)) {
            ++*total;
            if (pos_cmp((Pos){y, i}, at) <= 0)
                *idx = *total;
        }
    }
    return true;
}

/* The text that replaces a match.  With regular expressions \1 to \9 stand
 * for groups, \0 for the whole match, \n for a line break and \t for a tab. */
static void add_replacement(Str *o, const char *s, const regmatch_t *sub)
{
    const char *w = f_with.s, *e = w + f_with.n;
    if (!opt_regex) {
        str_add(o, w, (size_t)f_with.n);
        return;
    }
    for (; w < e; w++) {
        if (*w != '\\' || w + 1 == e) {
            str_add(o, w, 1);
            continue;
        }
        w++;
        if (*w >= '0' && *w <= '9') {
            const regmatch_t *m = &sub[*w - '0'];
            if (m->rm_so >= 0)
                str_add(o, s + m->rm_so, (size_t)(m->rm_eo - m->rm_so));
        } else {
            str_add(o, *w == 'n' ? "\n" : *w == 't' ? "\t" : w, 1);
        }
    }
}

/* ---- 13 commands ------------------------------------------------------ */

enum {
    C_NONE, C_NEW, C_OPEN, C_SAVE, C_SAVEAS, C_CLOSE, C_EXIT,
    C_UNDO, C_REDO, C_CUT, C_COPY, C_PASTE, C_DELETE, C_SELALL, C_MARK, C_DELLINE, C_DUPLINE, C_LINEUP, C_LINEDOWN, C_COMMENT,
    C_FIND, C_NEXT, C_PREV, C_REPLACE, C_GOTO, C_BRACKET,
    C_RELOAD, C_NUMBERS, C_SYNTAX, C_WRAP, C_SPLIT, C_OTHER, C_TAIL, C_NEXTFILE,
    C_PALETTE, C_FILTER, C_FOLDER, C_RESULTS, C_SETMARK, C_NEXTMARK, C_PREVMARK, C_NOMARKS, C_COLUMN, C_TRIM, C_BLANKS,
    C_LAST, C_SESSION, C_MARKS, C_RECORD, C_PLAY, C_PLAYN, C_CHANGES, C_NEXTCHG, C_PREVCHG, C_FILE,
    C_RECENT = C_FILE + MAXBUF, C_THEME = C_RECENT + HISTORY, C_TAB, C_SPACES, C_INDENT, C_CRLF, C_HELP, C_ABOUT
};

static bool quitting;

static void moved_cursor(Buf *b)
{
    b->want = -1;
    b->follow = true;
    b->joinkind = JOIN_NONE;
}

static void clear_sel(Buf *b) { b->sel = b->mark = b->col = false; }

static void edited(Buf *b)
{
    b->want = -1;
    b->follow = true;
    show_matches = false;
    clear_sel(b);
}

static void col_delete(Buf *b, int from, int to);
static void col_insert(Buf *b, const char *s, size_t n, bool each);
static void col_copy(const Buf *b);
static void paste_text(Buf *b, const char *s, size_t n, int cols);

static bool delete_sel(Buf *b)
{
    if (col_on(b)) {
        if (b->ca == b->cc)
            return false;
        col_delete(b, imin(b->ca, b->cc), imax(b->ca, b->cc));
        return true;
    }
    if (!has_sel(b))
        return false;
    Pos s, e;
    sel_range(b, &s, &e);
    ed_delete(b, s, e, JOIN_NONE);
    b->c = s;
    edited(b);
    return true;
}

static void insert_text(Buf *b, const char *s, size_t n, int kind)
{
    bool g = has_sel(b);
    if (g) {
        group_begin(b);
        delete_sel(b);
    }
    Pos p = ed_insert(b, b->c, s, n, kind);
    b->c = p;
    if (g)
        group_end(b);
    edited(b);
}

/* Pasted text: one kind of line break, valid UTF-8, no control characters. */
static void insert_paste(Buf *b, const Str *p)
{
    Str t = {0};
    for (size_t i = 0; i < p->n;) {
        uint32_t c;
        int l = dec(p->s + i, (int)(p->n - i > 8 ? 8 : p->n - i), &c);
        if (c == '\r') {
            str_add(&t, "\n", 1);
            if (i + 1 < p->n && p->s[i + 1] == '\n')
                i++;
        } else if ((c & ~0xffu) == BAD) {
            str_add(&t, "?", 1);
        } else if (c >= 32 || c == '\t' || c == '\n') {
            str_add(&t, p->s + i, (size_t)l);
        }
        i += (size_t)l;
    }
    if (t.n)
        paste_text(b, t.s, t.n, 0);
    free(t.s);
}

/* Also gives copied text to the clipboard of the user's own computer:
 * OSC 52 travels through SSH to the terminal program. */
static void osc52(const char *s, size_t n)
{
    static const char B[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (n > 100000 || term_linux)
        return;
    Str t = {0};
    str_puts(&t, "\x1b]52;c;");
    for (size_t i = 0; i < n; i += 3) {
        const unsigned char *u = (const unsigned char *)s + i;
        uint32_t v = (uint32_t)u[0] << 16 | (i + 1 < n ? (uint32_t)u[1] << 8 : 0) | (i + 2 < n ? u[2] : 0);
        char q[4] = {B[v >> 18], B[v >> 12 & 63], i + 1 < n ? B[v >> 6 & 63] : '=', i + 2 < n ? B[v & 63] : '='};
        str_add(&t, q, 4);
    }
    str_puts(&t, "\a");
    if (in_screen) { /* screen passes on strings of at most 768 bytes */
        for (size_t i = 0; i < t.n; i += 700) {
            str_puts(&out, "\x1bP");
            str_add(&out, t.s + i, t.n - i < 700 ? t.n - i : 700);
            str_puts(&out, "\x1b\\");
        }
    } else {
        str_add(&out, t.s, t.n);
        if (in_tmux) { /* for tmux without set-clipboard */
            str_puts(&out, "\x1bPtmux;\x1b");
            str_add(&out, t.s, t.n);
            str_puts(&out, "\x1b\\");
        }
    }
    free(t.s);
}

static bool copy_sel(Buf *b)
{
    if (!has_sel(b) && !(col_on(b) && b->ca != b->cc)) {
        say(false, "Nothing is selected. Use Shift and arrow keys, or F8.");
        return false;
    }
    clip.n = 0;
    clip_cols = 0;
    if (col_on(b)) {
        col_copy(b);
    } else {
        Pos s, e;
        size_t n;
        sel_range(b, &s, &e);
        char *t = get_range(b, s, e, &n);
        str_add(&clip, t, n);
        free(t);
    }
    osc52(clip.s, clip.n);
    b->mark = false;
    return true;
}

static Pos step_left(const Buf *b, Pos p)
{
    if (p.x > 0)
        p.x = prev_char(ln(b, p.y)->s, p.x);
    else if (p.y > 0)
        p = (Pos){p.y - 1, (int)ln(b, p.y - 1)->len};
    return p;
}

static Pos step_right(const Buf *b, Pos p)
{
    const Line *l = ln(b, p.y);
    if (p.x < (int)l->len)
        p.x = next_char(l->s, (int)l->len, p.x);
    else if (p.y < b->n - 1)
        p = (Pos){p.y + 1, 0};
    return p;
}

static Pos word_left(const Buf *b, Pos p)
{
    if (p.x == 0)
        return step_left(b, p);
    const char *s = ln(b, p.y)->s;
    while (p.x > 0 && !is_word(s[p.x - 1]))
        p.x--;
    while (p.x > 0 && is_word(s[p.x - 1]))
        p.x--;
    return p;
}

static Pos word_right(const Buf *b, Pos p)
{
    const Line *l = ln(b, p.y);
    if (p.x >= (int)l->len)
        return step_right(b, p);
    while (p.x < (int)l->len && is_word(l->s[p.x]))
        p.x++;
    while (p.x < (int)l->len && !is_word(l->s[p.x]))
        p.x++;
    return p;
}

/* Moves up or down by rows and tries to keep the column. */
static void move_rows(Buf *b, int d)
{
    Pos r = cursor_row(b);
    if (b->want < 0)
        b->want = row_col(ln(b, r.y), r.x, b->c.x);
    if (!cfg.wrap)
        r.y = clamp(r.y + d, 0, b->n - 1);
    else
        for (int i = abs(d); i > 0 && (d > 0 ? row_next(b, &r) : row_prev(b, &r)); i--)
            ;
    const Line *l = ln(b, r.y);
    int e = row_end(b, l, r.x), x = row_x(l, r.x, e < 0 ? (int)l->len : e, b->want);
    b->c = (Pos){r.y, e >= 0 && x >= e ? prev_char(l->s, e) : x};
}

static void set_pos(Buf *b, int y, int x)
{
    b->c.y = clamp(y, 0, b->n - 1);
    b->c.x = clamp(x, 0, (int)ln(b, b->c.y)->len);
}

static void new_line(Buf *b, bool indent)
{
    const Line *l = ln(b, b->c.y);
    int k = 0, end = b->c.x;
    if (has_sel(b)) {
        Pos s, e;
        sel_range(b, &s, &e);
        l = ln(b, s.y);
        end = s.x;
    }
    while (indent && k < end && (l->s[k] == ' ' || l->s[k] == '\t'))
        k++;
    char *t = xmalloc((size_t)k + 1);
    t[0] = '\n';
    if (k)
        memcpy(t + 1, l->s, (size_t)k);
    insert_text(b, t, (size_t)k + 1, JOIN_NONE);
    free(t);
}

/* Tab and Shift+Tab: indent the selected lines, or insert at the cursor. */
static void indent_key(Buf *b, bool back_out)
{
    char pad[17];
    int unit = b->spaces ? clamp(b->step, 1, 16) : 1;
    memset(pad, b->spaces ? ' ' : '\t', sizeof pad);
    if (col_on(b)) {
        if (!back_out)
            col_insert(b, pad, (size_t)(b->spaces ? unit - imin(b->ca, b->cc) % unit : 1), false);
        return;
    }
    bool multi = has_sel(b) && b->an.y != b->c.y;
    if (!multi && !back_out) {
        if (b->spaces)
            unit -= x_to_col(ln(b, b->c.y), b->c.x) % unit;
        insert_text(b, pad, (size_t)unit, JOIN_TYPE);
        return;
    }
    Pos s = b->c, e = b->c;
    if (multi)
        sel_range(b, &s, &e);
    int last = multi && e.x == 0 ? e.y - 1 : e.y;
    group_begin(b);
    for (int y = s.y; y <= last; y++) {
        const Line *l = ln(b, y);
        int d = 0;
        if (!back_out) {
            if (!l->len)
                continue;
            ed_insert(b, (Pos){y, 0}, pad, (size_t)unit, JOIN_NONE);
            d = unit;
        } else {
            int k = 0;
            if (l->len && l->s[0] == '\t')
                k = 1;
            else
                while (k < (int)l->len && k < b->step && l->s[k] == ' ')
                    k++;
            ed_delete(b, (Pos){y, 0}, (Pos){y, k}, JOIN_NONE);
            d = -k;
        }
        if (b->c.y == y && !(b->c.x == 0 && d > 0))
            b->c.x = imax(b->c.x + d, 0);
        if (b->an.y == y && !(b->an.x == 0 && d > 0))
            b->an.x = imax(b->an.x + d, 0);
    }
    group_end(b);
    b->want = -1;
    b->follow = true;
}

/* Columns.  A block is the text between two columns on several lines; the
 * columns count cells of the screen from the start of the line, so they may be
 * past its end.  With both columns the same it is a cursor on every line.  A
 * tab or a wide letter belongs to the block if the block covers its start. */
#define COL_MAX 10000

static void col_place(Buf *b, int y0, int a, int y1, int c)
{
    int y[] = {y0, y1}, v[] = {a, c};
    Pos *p[] = {&b->an, &b->c};
    for (int i = 0; i < 2; i++) {
        const Line *l = ln(b, y[i]);
        *p[i] = (Pos){y[i], row_x(l, 0, (int)l->len, v[i])};
    }
    b->ca = a;
    b->cc = c;
    b->sel = b->col = true;
    b->want = -1;
    b->follow = true;
}

/* Typing in a block one letter after another is one step of undo. */
static void col_begin(Buf *b)
{
    if (b->joinkind == JOIN_COLUMN && !b->gdepth && b->nop && b->upos == b->nop && b->saved != b->upos &&
        b->op[b->nop - 1].grp == b->grp)
        b->grp--;
    group_begin(b);
}

static void col_delete(Buf *b, int from, int to)
{
    int y0 = b->an.y, y1 = b->c.y;
    col_begin(b);
    for (int y = imin(y0, y1); y <= imax(y0, y1); y++) {
        const Line *l = ln(b, y);
        int n = (int)l->len;
        ed_delete(b, (Pos){y, row_x(l, 0, n, from)}, (Pos){y, row_x(l, 0, n, to)}, JOIN_NONE);
    }
    group_end(b);
    edited(b);
    b->joinkind = JOIN_COLUMN;
    col_place(b, y0, from, y1, from);
}

static int text_width(const char *s, size_t n, int from)
{
    int v = from;
    for (size_t i = 0; i < n;) {
        uint32_t c;
        i += (size_t)dec(s + i, (int)(n - i), &c);
        v = advance(c, v);
    }
    return v - from;
}

/* Replaces the block on every line with s, or its first line with the first
 * line of s and so on.  Short lines are filled with spaces. */
static void col_insert(Buf *b, const char *s, size_t n, bool each)
{
    int y0 = b->an.y, y1 = b->c.y, c0 = imin(b->ca, b->cc), c1 = imax(b->ca, b->cc), w = 0;
    for (size_t i = 0, k; i <= n; i += k + 1) {
        const char *q = each && i < n ? memchr(s + i, '\n', n - i) : NULL;
        k = q ? (size_t)(q - s) - i : n - i;
        w = imax(w, text_width(s + i, k, c0));
    }
    col_begin(b);
    for (int y = imin(y0, y1); y <= imax(y0, y1); y++) {
        const char *q = each ? memchr(s, '\n', n) : NULL;
        size_t k = q ? (size_t)(q - s) : n;
        const Line *l = ln(b, y);
        int x = row_x(l, 0, (int)l->len, c0);
        ed_delete(b, (Pos){y, x}, (Pos){y, row_x(l, 0, (int)l->len, c1)}, JOIN_NONE);
        Str t = {0};
        bool end = x == (int)l->len;
        for (int v = end ? x_to_col(l, x) : c0; v < c0 && k; v++)
            str_add(&t, " ", 1);
        str_add(&t, s, k);
        for (int v = text_width(s, k, c0); v < w && !end; v++)
            str_add(&t, " ", 1);
        ed_insert(b, (Pos){y, x}, t.s, t.n, JOIN_NONE);
        free(t.s);
        n -= q ? k + 1 : 0;
        s = q ? q + 1 : s;
    }
    group_end(b);
    edited(b);
    b->joinkind = each ? JOIN_NONE : JOIN_COLUMN;
    col_place(b, y0, c0 + w, y1, c0 + w);
}

static void col_copy(const Buf *b)
{
    int y0 = imin(b->an.y, b->c.y), y1 = imax(b->an.y, b->c.y), c0 = 0, c1 = 0;
    for (int y = y0; y <= y1 && col_row(b, y, &c0, &c1); y++) {
        const Line *l = ln(b, y);
        int x = row_x(l, 0, (int)l->len, c0), e = row_x(l, 0, (int)l->len, c1);
        if (y > y0)
            str_add(&clip, "\n", 1);
        if (e > x)
            str_add(&clip, l->s + x, (size_t)(e - x));
    }
    clip_cols = c1 - c0;
}

/* Pastes text, and a block as a block; cols: the width of the block or 0. */
static void paste_text(Buf *b, const char *s, size_t n, int cols)
{
    int lines = 1, rows = abs(b->an.y - b->c.y) + 1;
    for (size_t i = 0; i < n; i++)
        lines += s[i] == '\n';
    if (col_on(b)) {
        bool last = !cols && lines == rows + 1 && s[n - 1] == '\n'; /* whole lines were copied */
        if (lines == 1 || lines - last == rows) {
            col_insert(b, s, n - last, lines > 1);
            return;
        }
    }
    if (!cols && !col_on(b)) {
        insert_text(b, s, n, JOIN_NONE);
        return;
    }
    group_begin(b);
    delete_sel(b);
    int y = b->c.y, col = x_to_col(ln(b, y), b->c.x);
    if (col_on(b)) {
        y = imin(b->an.y, y);
        col = b->cc;
        set_pos(b, y, row_x(ln(b, y), 0, (int)ln(b, y)->len, col));
        clear_sel(b);
    }
    if (cols) {
        int tail = b->n > 1 && !ln(b, b->n - 1)->len; /* the last line break stays last */
        while (y + lines > b->n - tail)
            ed_insert(b, (Pos){b->n - 1, (int)ln(b, b->n - 1)->len}, "\n", 1, JOIN_NONE);
        col_place(b, y + lines - 1, col, y, col);
        col_insert(b, s, n, true);
        clear_sel(b);
    } else {
        insert_text(b, s, n, JOIN_NONE);
    }
    group_end(b);
}

/* Starts a block at the cursor, or makes one of the selected text. */
static bool col_start(Buf *b)
{
    if (cfg.wrap) {
        say(true, "Columns cannot be used with word wrap. Alt+Z turns it off.");
        return false;
    }
    if (!has_sel(b))
        b->an = b->c;
    col_place(b, b->an.y, x_to_col(ln(b, b->an.y), b->an.x), b->c.y, x_to_col(ln(b, b->c.y), b->c.x));
    return true;
}

static void col_move(Buf *b, const Ev *e)
{
    int y = b->c.y, v = b->cc, page = imax(text_h() - 1, 1);
    const Line *l = ln(b, y);
    int n = (int)l->len, x = row_x(l, 0, n, v), end = x_to_col(l, n);
    switch (e->key) {
    case K_UP: y--; break;
    case K_DOWN: y++; break;
    case K_PGUP: scroll_rows(b, -page); y -= page; break;
    case K_PGDN: scroll_rows(b, page); y += page; break;
    case K_RIGHT: v = v < end ? x_to_col(l, next_char(l->s, n, x)) : v + 1; break;
    case K_LEFT: v = v > end ? v - 1 : x_to_col(l, x) < v ? x_to_col(l, x) : x ? x_to_col(l, prev_char(l->s, x)) : 0; break;
    case K_HOME:
        if (e->mod & CTRL)
            y = 0;
        else
            v = 0;
        break;
    case K_END: /* the end of the longest line of the block */
        if (e->mod & CTRL) {
            y = b->n - 1;
            break;
        }
        v = 0;
        for (int i = imin(b->an.y, y); i <= imax(b->an.y, y); i++)
            v = imax(v, x_to_col(ln(b, i), (int)ln(b, i)->len));
        break;
    default: break;
    }
    y = clamp(y, 0, b->n - 1);
    v = clamp(v, 0, COL_MAX);
    macro_fail = macro_fail || (macro_many && y == b->c.y && v == b->cc);
    col_place(b, b->an.y, b->ca, y, v);
    b->joinkind = JOIN_NONE;
}

static void col_erase(Buf *b, bool backspace)
{
    if (delete_sel(b))
        return;
    int v = b->cc;
    const Line *l = ln(b, b->c.y);
    int n = (int)l->len, x = row_x(l, 0, n, v), end = x_to_col(l, n);
    if (!backspace)
        col_delete(b, v, v < end ? imax(x_to_col(l, next_char(l->s, n, x)), v + 1) : v + 1);
    else if (v)
        col_delete(b, v <= end && x ? x_to_col(l, prev_char(l->s, x)) : v - 1, v);
}

static void delete_key(Buf *b, bool backspace, bool word)
{
    if (col_on(b)) {
        col_erase(b, backspace);
        return;
    }
    if (delete_sel(b)) {
        b->joinkind = JOIN_NONE;
        return;
    }
    Pos p = b->c;
    if (backspace) {
        Pos q = word ? word_left(b, p) : step_left(b, p);
        ed_delete(b, q, p, JOIN_BACK);
        b->c = q;
    } else {
        ed_delete(b, p, word ? word_right(b, p) : step_right(b, p), JOIN_DEL);
    }
    edited(b);
}

static void delete_line(Buf *b)
{
    int y = b->c.y;
    if (y < b->n - 1)
        ed_delete(b, (Pos){y, 0}, (Pos){y + 1, 0}, JOIN_NONE);
    else if (y > 0) {
        ed_delete(b, (Pos){y - 1, (int)ln(b, y - 1)->len}, (Pos){y, (int)ln(b, y)->len}, JOIN_NONE);
        y--;
    } else
        ed_delete(b, (Pos){0, 0}, (Pos){0, (int)ln(b, 0)->len}, JOIN_NONE);
    set_pos(b, y, 0);
    edited(b);
}

static void duplicate_line(Buf *b)
{
    const Line *l = ln(b, b->c.y);
    char *t = xmalloc((size_t)l->len + 1);
    if (l->len)
        memcpy(t, l->s, l->len);
    t[l->len] = '\n';
    ed_insert(b, (Pos){b->c.y, 0}, t, (size_t)l->len + 1, JOIN_NONE);
    free(t);
    b->c.y++;
    edited(b);
}

/* the lines of the selection, or the line of the cursor */
static void sel_lines(const Buf *b, int *first, int *last)
{
    Pos s = b->c, e = b->c;
    if (col_on(b)) {
        *first = imin(s.y, b->an.y);
        *last = imax(s.y, b->an.y);
        return;
    }
    if (has_sel(b))
        sel_range(b, &s, &e);
    *first = s.y;
    *last = e.y > s.y && !e.x ? e.y - 1 : e.y;
}

static void move_lines(Buf *b, int d)
{
    int s, e;
    sel_lines(b, &s, &e);
    bool tail = !ln(b, b->n - 1)->len; /* the empty line after the last line break stays last */
    if (d < 0 ? !s || (s == b->n - 1 && tail) : e + 1 >= b->n - tail)
        return;
    /* the line next to them moves to their other side */
    const Line *l = ln(b, d < 0 ? s - 1 : e + 1);
    size_t n = l->len;
    char *t = xmalloc(n + 2);
    t[0] = t[n + 1] = '\n';
    if (n)
        memcpy(t + 1, l->s, n);
    bool mark = mark_at(b, d < 0 ? s - 1 : e + 1);
    group_begin(b);
    if (d < 0) {
        ed_insert(b, (Pos){e, (int)ln(b, e)->len}, t, n + 1, JOIN_NONE);
        ed_delete(b, (Pos){s - 1, 0}, (Pos){s, 0}, JOIN_NONE);
    } else {
        ed_delete(b, (Pos){e, (int)ln(b, e)->len}, (Pos){e + 1, (int)n}, JOIN_NONE);
        ed_insert(b, (Pos){s, 0}, t + 1, n + 1, JOIN_NONE);
    }
    group_end(b);
    free(t);
    mark_set(b, d < 0 ? e : s, mark);
    Pos *p[] = {&b->c, &b->an};
    for (int i = 0; i < 2; i++) {
        p[i]->y += d;
        if (p[i]->y >= b->n)
            to_end(p[i], b);
    }
    b->follow = true;
    show_matches = false;
}

static void comment_insert(Buf *b, Pos p, const char *s)
{
    bool here = !has_sel(b) && !pos_cmp(b->c, p); /* the cursor stays at the same letter */
    Pos e = ed_insert(b, p, s, strlen(s), JOIN_NONE);
    if (here)
        b->c = e;
    else
        shift_insert(&b->c, p, e);
    shift_insert(&b->an, p, e);
}

static void comment_delete(Buf *b, int y, int x, int n)
{
    Pos p = {y, x}, e = {y, x + n};
    ed_delete(b, p, e, JOIN_NONE);
    shift_delete(&b->c, p, e);
    shift_delete(&b->an, p, e);
}

/* Makes the selected lines comments, or removes the comment marks if all of
 * them have one.  Empty lines are left alone. */
static void toggle_comment(Buf *b)
{
    const Lang *L = b->lang;
    const char *lc = L ? L->lc : "#", *lc2 = L ? L->lc2 : NULL, *bo = L ? L->bo : NULL, *bc = L ? L->bc : NULL;
    if (!lc && !bo) {
        say(false, "This type of file has no comments.");
        return;
    }
    int first, last, ref = -1, width = 0, plain = 0, marked = 0;
    sel_lines(b, &first, &last);
    for (int y = first; y <= last; y++) {
        const Line *l = ln(b, y);
        int n = (int)l->len, k = 0;
        while (k < n && (l->s[k] == ' ' || l->s[k] == '\t'))
            k++;
        if (k == n)
            continue;
        if (ref < 0) { /* the marks go to the column of the least indented line */
            ref = y;
            width = k;
        } else {
            int i = 0;
            while (i < k && i < width && l->s[i] == ln(b, ref)->s[i])
                i++;
            width = i;
        }
        bool is = lc ? starts(l->s, n, k, lc) || (lc2 && starts(l->s, n, k, lc2)) : starts(l->s, n, k, bo);
        if (!lc) { /* only comments with an end: they must cover the whole line and nothing else */
            int e = n, q = (int)strlen(bc), from = is ? k + (int)strlen(bo) : 0;
            while (e > k && (l->s[e - 1] == ' ' || l->s[e - 1] == '\t'))
                e--;
            is = is && e - q >= from && !memcmp(l->s + e - q, bc, (size_t)q) && find_str(l->s, e - q, from, bc) < 0;
            if (!is && (find_str(l->s, n, 0, bo) >= 0 || find_str(l->s, n, 0, bc) >= 0)) {
                say(true, "Line %d already has a comment inside it.", y + 1);
                return;
            }
        }
        marked += is;
        plain += !is;
    }
    if (!plain && !marked) {
        say(false, "There is no text to comment out.");
        return;
    }
    group_begin(b);
    for (int y = first; y <= last; y++) {
        const Line *l = ln(b, y);
        int n = (int)l->len, k = 0;
        while (k < n && (l->s[k] == ' ' || l->s[k] == '\t'))
            k++;
        if (k == n)
            continue;
        char t[16];
        if (plain) {
            if (!lc) {
                snprintf(t, sizeof t, " %s", bc);
                ed_insert(b, (Pos){y, n}, t, strlen(t), JOIN_NONE);
            }
            snprintf(t, sizeof t, "%s ", lc ? lc : bo);
            comment_insert(b, (Pos){y, width}, t);
            continue;
        }
        if (!lc) {
            while (l->s[n - 1] == ' ' || l->s[n - 1] == '\t')
                n--;
            int q = (int)strlen(bc);
            n -= q;
            if (n - 1 > k + (int)strlen(bo) && l->s[n - 1] == ' ')
                n--, q++;
            comment_delete(b, y, n, q);
            l = ln(b, y);
        }
        int w = (int)strlen(!lc ? bo : starts(l->s, n, k, lc) ? lc : lc2);
        w += k + w < (int)l->len && l->s[k + w] == ' ';
        comment_delete(b, y, k, w);
    }
    group_end(b);
    if (col_on(b))
        clear_sel(b);
    b->want = -1;
    b->follow = true;
    show_matches = false;
}

static void select_match(Buf *b, Pos p, int len)
{
    b->an = p;
    b->c = (Pos){p.y, p.x + len};
    b->sel = true;
    b->mark = b->col = false;
    moved_cursor(b);
}

static void not_found(void)
{
    macro_fail = true;
    if (opt_regex && !rx_ok[0])
        say(true, "The regular expression is not valid: %s", rx_error);
    else
        say(true, "Not found: %.200s", f_find.s);
}

static void find_again(bool backward)
{
    Buf *b = cur();
    Pos p = b->c, s, e;
    bool wrapped;
    int len, idx, total;
    if (has_sel(b)) {
        sel_range(b, &s, &e);
        p = backward ? s : e;
    }
    show_matches = true;
    if (!find_text(b, p, backward, &s, &len, &wrapped)) {
        not_found();
        return;
    }
    select_match(b, s, len);
    if (wrapped && macro_many) /* a repeated macro goes through the file once */
        macro_fail = true;
    const char *w = !wrapped ? "" : backward ? "Continued from the end of the file" : "Continued from the start of the file";
    if (count_matches(b, s, &idx, &total))
        say(false, "Match %d of %d%s%s", idx, total, *w ? ". " : "", w);
    else if (*w)
        say(false, "%s", w);
}

/* a short selection becomes the text to search for */
static void find_default(const Buf *b)
{
    if (has_sel(b) && b->an.y == b->c.y) {
        Pos s, e;
        size_t n;
        sel_range(b, &s, &e);
        if (e.x - s.x < 200) {
            char *t = get_range(b, s, e, &n);
            field_set(&f_find, t);
            free(t);
        }
    }
    f_find.all = f_find.n > 0;
    f_find.cur = f_find.n;
    f_with.all = f_with.n > 0;
}

static void cmd_find(void)
{
    Item it[] = {
        {I_FIELD, 3, 2, 50, "&Find: ", &f_find, NULL, 0},
        {I_CHECK, 3, 4, 0, "&Match upper and lower case", NULL, &opt_case, 0},
        {I_CHECK, 3, 5, 0, "&Whole word", NULL, &opt_word, 0},
        {I_CHECK, 3, 6, 0, "&Regular expression", NULL, &opt_regex, 0},
        {I_BUTTON, 15, 8, 0, "Find &Next", NULL, NULL, 1},
        {I_BUTTON, 31, 8, 0, "&Cancel", NULL, NULL, -1},
    };
    find_default(cur());
    bool old = show_matches;
    show_matches = true; /* the matches light up while the text is typed */
    if (run_form("Find", 56, 10, it, LEN(it), 0, true) == 1 && f_find.n)
        find_again(false);
    else
        show_matches = old;
}

/* Replaces the matches of line y.  *added: how many lines there are more. */
static int replace_line(Buf *b, int y, int *added)
{
    const Line *l = ln(b, y);
    *added = 0;
    if (!l->len || (!opt_regex && (int)l->len < nneedle))
        return 0;
    const char *s = line_text(l);
    regmatch_t sub[10];
    int len, first = next_match(s, (int)l->len, 0, &len, sub), count = 0, at = first;
    if (first < 0)
        return 0;
    Str t = {0};
    for (int m = first; m >= 0; m = next_match(s, (int)l->len, at, &len, sub)) {
        str_add(&t, l->s + at, (size_t)(m - at));
        add_replacement(&t, l->s, sub);
        at = m + len;
        count++;
    }
    ed_delete(b, (Pos){y, first}, (Pos){y, at}, JOIN_NONE);
    *added = ed_insert(b, (Pos){y, first}, t.s, t.n, JOIN_NONE).y - y;
    free(t.s);
    return count;
}

static int replace_all(Buf *b)
{
    int count = 0, added;
    if (!search_prepare())
        return 0;
    group_begin(b);
    for (int y = 0; y < b->n; y += added + 1)
        count += replace_line(b, y, &added);
    group_end(b);
    set_pos(b, b->c.y, b->c.x);
    const Line *l = ln(b, b->c.y); /* not inside a character */
    while (b->c.x > 0 && b->c.x < (int)l->len && (l->s[b->c.x] & 0xc0) == 0x80)
        b->c.x--;
    return count;
}

/* Asks about each match, from the cursor around the whole file.  -1: there
 * were matches, but none was replaced. */
static int replace_each(Buf *b)
{
    Pos p = b->c, start, e, m;
    bool past = false, wrapped;
    int count = 0, len, none = 0;
    if (has_sel(b))
        sel_range(b, &p, &e);
    start = p;
    while (find_text(b, p, false, &m, &len, &wrapped)) {
        if (wrapped && past)
            break;
        past = past || wrapped;
        if (past && pos_cmp(m, start) >= 0)
            break;
        none = -1;
        select_match(b, m, len);
        draw_all(-1, NULL);
        int a = ask("Replace", "Replace this one?", curx < 0 || cury < H / 2, "&Replace", "&Skip", "&All", "&Cancel");
        if (a == 0) {
            regmatch_t sub[10];
            Str t = {0};
            const Line *l = ln(b, m.y);
            next_match(line_text(l), (int)l->len, m.x, &len, sub);
            add_replacement(&t, l->s, sub);
            e = (Pos){m.y, m.x + len};
            group_begin(b);
            ed_delete(b, m, e, JOIN_NONE);
            p = ed_insert(b, m, t.s, t.n, JOIN_NONE);
            group_end(b);
            free(t.s);
            shift_delete(&start, m, e);
            shift_insert(&start, m, p);
            b->c = p;
            b->sel = false;
            count++;
        } else if (a == 1) {
            p = (Pos){m.y, m.x + len};
        } else {
            count += a == 2 ? replace_all(b) : 0;
            break;
        }
    }
    return count ? count : none;
}

static void cmd_replace(void)
{
    Item it[] = {
        {I_FIELD, 3, 2, 50, "&Find:         ", &f_find, NULL, 0},
        {I_FIELD, 3, 4, 50, "Replace &with: ", &f_with, NULL, 0},
        {I_CHECK, 3, 6, 0, "&Match upper and lower case", NULL, &opt_case, 0},
        {I_CHECK, 3, 7, 0, "Wh&ole word", NULL, &opt_word, 0},
        {I_CHECK, 3, 8, 0, "&Regular expression (\\1 is the first group)", NULL, &opt_regex, 0},
        {I_BUTTON, 5, 10, 0, "Ask &Each Time", NULL, NULL, 1},
        {I_BUTTON, 25, 10, 0, "Replace &All", NULL, NULL, 2},
        {I_BUTTON, 43, 10, 0, "&Cancel", NULL, NULL, -1},
    };
    Buf *b = cur();
    find_default(b);
    bool old = show_matches;
    show_matches = true;
    int r = run_form("Replace", 56, 12, it, LEN(it), 0, true);
    if (r < 1 || !f_find.n) {
        show_matches = old;
        return;
    }
    int count = r == 2 ? replace_all(b) : replace_each(b);
    edited(b);
    if (count > 0)
        say(false, "%d replaced. Ctrl+Z takes it back.", count);
    else if (count < 0)
        say(false, "Nothing was replaced.");
    else
        not_found();
}

static void cmd_bracket(void)
{
    Buf *b = cur();
    Pos p, q;
    if (bracket_at_cursor(b, INT_MAX, &p, &q)) {
        b->c = q;
        b->sel = b->mark = false;
        moved_cursor(b);
    } else {
        say(false, "There is no bracket with a partner at the cursor.");
    }
}

static void cmd_goto(void)
{
    static Field f;
    char t[64];
    Buf *b = cur();
    snprintf(t, sizeof t, "&Line (1-%d): ", b->n);
    Item it[] = {
        {I_FIELD, 3, 2, 34, t, &f, NULL, 0},
        {I_BUTTON, 10, 4, 0, "&OK", NULL, NULL, 1},
        {I_BUTTON, 20, 4, 0, "&Cancel", NULL, NULL, -1},
    };
    f.all = f.n > 0;
    if (run_form("Go to Line", 40, 6, it, LEN(it), 0, false) != 1 || !f.n)
        return;
    long v = strtol(f.s, NULL, 10);
    set_pos(b, v < 1 ? 0 : v > b->n ? b->n - 1 : (int)v - 1, 0);
    clear_sel(b);
    moved_cursor(b);
    b->top = imax(b->c.y - text_h() / 2, 0);
    b->topx = 0;
}

static void oops(const char *what, const char *path)
{
    char t[700];
    snprintf(t, sizeof t, "%s\n%.500s\n%s", what, path, strerror(errno));
    ask("Error", t, false, "&OK", NULL, NULL, NULL);
}

static void signals_init(void);

static void dir_of(const Buf *b, char *o, size_t cap)
{
    const char *s = b->path ? strrchr(b->path, '/') : NULL;
    if (s)
        snprintf(o, cap, "%.*s", s == b->path ? 1 : (int)(s - b->path), b->path);
    else
        snprintf(o, cap, "%s", b->path ? "." : "");
}

/* Makes another file the current one.  Its text may have changed meanwhile. */
static void set_cur(int i)
{
    curbuf = i;
    Buf *b = cur();
    Pos *p[] = {&b->c, &b->an};
    for (int k = 0; k < 2; k++) {
        p[k]->y = clamp(p[k]->y, 0, b->n - 1);
        p[k]->x = clamp(p[k]->x, 0, (int)ln(b, p[k]->y)->len);
    }
}

static void other_window(void)
{
    View v = view_get(cur());
    Buf *b = cur();
    int i = 0;
    while (i < nbuf - 1 && bufs[i] != other_buf)
        i++;
    set_cur(i);
    view_set(cur(), other);
    other = v;
    other_buf = b;
    active = geo = !active;
}

static void split_window(void)
{
    split = !split;
    active = geo = 0;
    split_rows = 0;
    if (split) {
        other = view_get(cur());
        other.sel = other.mark = false;
        other_buf = cur();
        if (H < 10)
            say(true, "The terminal is too low to show two windows.");
    }
    cur()->follow = true;
}

/* b is about to be closed: the other window shows `next` instead */
static void leave_buf(Buf *b, Buf *next)
{
    if (split && other_buf == b) {
        other_buf = next;
        other = view_get(next);
        other.sel = other.mark = false;
    }
}

static bool have_sudo(void)
{
    const char *p = getenv("PATH");
    char t[PATH_MAX];
    if (geteuid() == 0)
        return false;
    while (p && *p) {
        int n = (int)strcspn(p, ":");
        if (n && snprintf(t, sizeof t, "%.*s/sudo", n, p) < (int)sizeof t && access(t, X_OK) == 0)
            return true;
        p += n + (p[n] == ':');
    }
    return false;
}

/* Runs "sudo dcedit --write-file PATH" with the text as its input.  The text is
 * complete before sudo starts, so nothing can cut it short, and the file is
 * saved in the same safe way as without sudo. */
static bool sudo_save(Buf *b, const char *path)
{
    char exe[PATH_MAX], full[PATH_MAX * 2] = "";
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    int fd = memfd_create("dcedit", MFD_CLOEXEC), status = -1;
    bool ok = n > 0 && fd >= 0 && buf_write(b, fd) && lseek(fd, 0, SEEK_SET) == 0;
    if (path[0] != '/' && getcwd(full, PATH_MAX))
        strcat(full, "/");
    ok = ok && strlen(path) < PATH_MAX;
    if (!ok) {
        if (fd >= 0)
            close(fd);
        oops("Cannot start sudo to save", path);
        return false;
    }
    exe[n] = 0;
    strcat(full, path);
    term_restore();
    printf("\nSaving %s with sudo.\n", full);
    fflush(stdout);
    signal(SIGINT, SIG_IGN); /* Ctrl+C at the password is for sudo only */
    signal(SIGQUIT, SIG_IGN);
    pid_t pid = fork();
    if (pid == 0) {
        static const int S[] = {SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGTSTP, SIGPIPE, SIGWINCH};
        for (int i = 0; i < LEN(S); i++)
            signal(S[i], SIG_DFL);
        sigprocmask(SIG_SETMASK, &wait_mask, NULL);
        dup2(fd, 0);
        execlp("sudo", "sudo", "--", exe, "--write-file", full, (char *)NULL);
        _exit(127);
    }
    close(fd);
    if (pid > 0)
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
            ;
    ok = pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (!ok) {
        char t[256];
        fputs("\nThe file was not saved. Press Enter to go back to the editor.", stdout);
        fflush(stdout);
        while (read(tty_in, t, sizeof t) < 0 && errno == EINTR)
            ;
    }
    signals_init();
    term_start();
    struct stat st;
    if (ok && stat(path, &st) == 0)
        buf_stat(b, &st);
    if (!ok)
        say(true, "Not saved");
    return ok;
}

static bool save_buf(Buf *b, bool as)
{
    char p[PATH_MAX], d[PATH_MAX], t[900];
    struct stat st;
    if (!b->path || as) {
        dir_of(b, d, sizeof d);
        if (!file_dialog(true, d, b->path ? base_name(b->path) : "", p, sizeof p))
            return false;
        if (stat(p, &st) == 0 && !(b->exists && st.st_dev == b->dev && st.st_ino == b->ino)) {
            snprintf(t, sizeof t, "%.500s\nalready exists. Replace it?", p);
            if (ask("Save As", t, false, "&Replace", "&Cancel", NULL, NULL) != 0)
                return false;
        }
    } else {
        snprintf(p, sizeof p, "%s", b->path);
        if (b->exists && stat(p, &st) == 0 && disk_differs(b, &st)) {
            snprintf(t, sizeof t, "%.500s\nwas changed by another program after you opened it.\nOverwrite those changes?", p);
            if (ask("Save", t, false, "&Overwrite", "&Cancel", NULL, NULL) != 0)
                return false;
        }
    }
    bool latin1 = b->latin1;
    if (latin1 && !fits_latin1(b)) {
        if (ask("Save", "This file is Latin-1, but the text now has characters\nthat Latin-1 does not have. Save it as UTF-8?",
                false, "&Save as UTF-8", "&Cancel", NULL, NULL) != 0)
            return false;
        b->latin1 = false;
    }
    if (!buf_save(b, p)) {
        bool ok = false;
        if (errno != EACCES && errno != EPERM) {
            oops("Cannot save", p);
        } else {
            bool sudo = have_sudo();
            snprintf(t, sizeof t, "You do not have the right to write to\n%.500s", p);
            int a = ask("Save", t, false, sudo ? "Save with s&udo" : "Save &As...", sudo ? "Save &As..." : "&Cancel",
                        sudo ? "&Cancel" : NULL, NULL);
            if (sudo && a == 0)
                ok = sudo_save(b, p);
            else if (a == (sudo ? 1 : 0)) {
                b->latin1 = latin1;
                return save_buf(b, true);
            }
        }
        if (!ok) {
            b->latin1 = latin1;
            return false;
        }
    }
    if (!b->path || strcmp(b->path, p)) {
        backup_remove(b);
        buf_set_path(b, p);
        b->lang = lang_find(b);
        hl_reset(b);
    }
    b->readonly = access(p, W_OK) != 0;
    b->meta_dirty = false;
    b->saved = b->upos;
    b->joinkind = JOIN_NONE;
    base_set(b, BASE_SAME);
    backup_remove(b);
    say(false, "Saved %.150s (%d lines)", base_name(p), b->n - (b->n > 1 && !ln(b, b->n - 1)->len));
    return true;
}

/* false: the user wants to keep the file open */
static bool may_close(Buf *b)
{
    if (!is_dirty(b))
        return true;
    char t[600];
    snprintf(t, sizeof t, "Save the changes to\n%.500s?", title_of(b));
    int a = ask("dcedit", t, false, "&Save", "&Don't Save", "&Cancel", NULL);
    return a == 1 || (a == 0 && save_buf(b, false));
}

static void add_buf(Buf *b)
{
    Buf *c = nbuf ? cur() : NULL;
    if (c && !c->path && !is_dirty(c) && !c->nop && c->n == 1 && !ln(c, 0)->len) { /* unused and empty */
        bufs[curbuf] = b;
        leave_buf(c, b);
        buf_free(c);
        return;
    }
    bufs[nbuf] = b;
    curbuf = nbuf++;
}

/* Reads a backup into a new Buf; the file it belongs to goes to its path. */
static Buf *backup_read(const char *name, struct stat *st)
{
    char p[PATH_MAX], *s = NULL, *q;
    size_t n = 0;
    int fd = state_path(p, sizeof p, name, false) ? open(p, O_RDONLY | O_CLOEXEC | O_NOFOLLOW) : -1, latin1, crlf;
    if (fd < 0)
        return NULL;
    bool ok = fstat(fd, st) == 0 && S_ISREG(st->st_mode) && read_all(fd, (size_t)st->st_size, &s, &n);
    close(fd);
    if (!ok)
        return NULL;
    s[n < (size_t)st->st_size + 4096 ? n : n - 1] = 0;
    int at = 0;
    if (sscanf(s, "dcedit-backup 1\nlatin1 %d\ncrlf %d\npath%n", &latin1, &crlf, &at) < 2 || !at ||
        !(q = strchr(s + at, '\n'))) {
        free(s);
        return NULL;
    }
    *q++ = 0;
    Buf *b = buf_new();
    if (s[at + 1])
        b->path = xstrdup(s + at + 1);
    size_t head = (size_t)(q - s);
    memmove(s, q, n - head);
    if (!buf_fill(b, s, n - head, true)) {
        buf_free(b);
        return NULL;
    }
    b->latin1 = latin1 != 0;
    b->crlf = crlf != 0;
    return b;
}

static bool is_dcedit(int pid)
{
    char p[40], t[32] = "";
    snprintf(p, sizeof p, "/proc/%d/comm", pid);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    ssize_t n = read(fd, t, sizeof t - 1);
    close(fd);
    return n > 0 && !strncmp(t, "dcedit", 6);
}

/* Offers unsaved text that an interrupted session left behind. */
static void backup_offer(Buf *b)
{
    char p[PATH_MAX], prefix[20], found[8][256], t[900], when[40];
    int n = 0;
    snprintf(prefix, sizeof prefix, "%016llx-", (unsigned long long)path_hash(b));
    DIR *d = state_path(p, sizeof p, "", false) ? opendir(p) : NULL;
    if (!d)
        return;
    for (struct dirent *e; n < LEN(found) && (e = readdir(d));) {
        size_t l = strlen(e->d_name);
        if (!strncmp(e->d_name, prefix, strlen(prefix)) && l > 4 && !strcmp(e->d_name + l - 4, ".bak"))
            snprintf(found[n++], sizeof found[0], "%s", e->d_name);
    }
    closedir(d);
    for (int i = 0; i < n; i++) {
        int pid = atoi(found[i] + strlen(prefix));
        struct stat st;
        if (pid == (int)getpid())
            continue;
        if (is_dcedit(pid)) {
            if (b->path)
                say(true, "Another dcedit (process %d) has unsaved changes to this file.", pid);
            continue;
        }
        Buf *o = backup_read(found[i], &st);
        if (!o)
            continue;
        if ((o->path != NULL) == (b->abs != NULL) && (!o->path || !strcmp(o->path, b->abs))) {
            struct tm tm;
            localtime_r(&st.st_mtim.tv_sec, &tm);
            strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tm);
            snprintf(t, sizeof t, "An interrupted session left unsaved changes to\n%.500s\nfrom %s.", title_of(b), when);
            int a = ask("Recover", t, false, "&Recover", "&Delete Them", "&Not Now", NULL);
            if (a == 0) {
                buf_adopt(b, o);
                b->meta_dirty = b->meta_dirty || b->latin1 != o->latin1 || b->crlf != o->crlf;
                b->latin1 = o->latin1;
                b->crlf = o->crlf;
                if (is_dirty(b) && backup_write(b))
                    b->bak_changes = b->changes;
                say(false, "Recovered. Ctrl+S saves the text, Ctrl+Z takes it back.");
            }
            if ((a == 0 && (b->bak[0] || !is_dirty(b))) || a == 1)
                if (state_path(p, sizeof p, found[i], false))
                    unlink(p);
        }
        buf_free(o);
    }
}

static bool open_path(const char *path, int line)
{
    struct stat st;
    if (stat(path, &st) == 0)
        for (int i = 0; i < nbuf; i++)
            if (bufs[i]->exists && bufs[i]->dev == st.st_dev && bufs[i]->ino == st.st_ino) {
                set_cur(i);
                return true;
            }
    if (nbuf == MAXBUF) {
        say(true, "Too many open files");
        return false;
    }
    Buf *b = buf_load(path);
    if (!b) {
        if (tty_active)
            oops("Cannot open", path);
        return false;
    }
    add_buf(b);
    int i = history_find(b);
    if (line > 0 || i >= 0) { /* the given line, or the place of the last time */
        set_pos(b, line > 0 ? line - 1 : hist[i].line, line > 0 ? 0 : hist[i].x);
        const Line *l = ln(b, b->c.y);
        while (b->c.x > 0 && b->c.x < (int)l->len && (l->s[b->c.x] & 0xc0) == 0x80)
            b->c.x--;
        b->top = imax(b->c.y - text_h() / 2, 0);
    }
    for (char *m = i >= 0 ? hist[i].marks : NULL; m && *m == ',';) {
        long y = strtol(m + 1, &m, 10);
        if (y >= 0 && y < b->n)
            mark_set(b, (int)y, true);
    }
    history_note(b);
    if (!b->exists)
        say(false, "New file");
    if (tty_active)
        backup_offer(b);
    return true;
}

/* The session: the open files and windows, for the next time.
 *   file LINE BYTE TOP PATH
 *   view CURRENT SPLIT ACTIVE ROWS OTHER LINE BYTE TOP      the two windows */
static void session_save(void)
{
    char p[PATH_MAX], t[PATH_MAX + 8];
    int count = 0, now = 0, second = 0;
    for (int i = 0; i < nbuf; i++)
        count += memorable(bufs[i]);
    if (!count || !state_path(p, sizeof p, "session", true))
        return;
    snprintf(t, sizeof t, "%s.%d", p, (int)getpid());
    int fd = open(t, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!f)
        return;
    fputs("dcedit-session 1\n", f);
    count = 0;
    for (int i = 0; i < nbuf; i++) {
        const Buf *b = bufs[i];
        if (!memorable(b))
            continue;
        now = i == curbuf ? count : now;
        second = b == other_buf ? count : second;
        fprintf(f, "file %d %d %d %s\n", b->c.y, b->c.x, b->top, b->abs);
        count++;
    }
    bool two = split && memorable(other_buf) && memorable(cur());
    fprintf(f, "view %d %d %d %d %d %d %d %d\n", now, two, active, split_rows, second, other.c.y, other.c.x, other.top);
    if (fclose(f) != 0 || rename(t, p) != 0)
        unlink(t);
}

static bool session_exists(void)
{
    char p[PATH_MAX];
    return state_path(p, sizeof p, "session", false) && access(p, R_OK) == 0;
}

static void session_open(void)
{
    char p[PATH_MAX], l[PATH_MAX + 60];
    int found[MAXBUF], n = 0, count = 0, missing = 0, v[8];
    FILE *f = state_path(p, sizeof p, "session", false) ? fopen(p, "re") : NULL;
    if (!f || !fgets(l, sizeof l, f) || strcmp(l, "dcedit-session 1\n")) {
        say(false, "There is no earlier session.");
        if (f)
            fclose(f);
        return;
    }
    while (fgets(l, sizeof l, f)) {
        int at = 0;
        struct stat st;
        l[strcspn(l, "\n")] = 0;
        if (sscanf(l, "file %d %d %d %n", &v[0], &v[1], &v[2], &at) == 3 && l[at] == '/' && n < MAXBUF) {
            found[n] = 0;
            if (stat(l + at, &st) != 0) {
                missing++;
            } else if (open_path(l + at, 0)) {
                Buf *b = cur();
                set_pos(b, v[0], v[1]);
                clear_sel(b);
                b->top = clamp(v[2], 0, b->n - 1);
                b->topx = 0;
                found[n] = b->id;
                count++;
            }
            n++;
        } else if (sscanf(l, "view %d %d %d %d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) == 8) {
            int now = -1, second = -1;
            for (int i = 0; i < nbuf; i++) {
                now = v[0] >= 0 && v[0] < n && bufs[i]->id == found[v[0]] ? i : now;
                second = v[4] >= 0 && v[4] < n && bufs[i]->id == found[v[4]] ? i : second;
            }
            if (now >= 0)
                set_cur(now);
            if (v[1] && !split && now >= 0 && second >= 0) {
                Pos c = {clamp(v[5], 0, bufs[second]->n - 1), 0};
                c.x = clamp(v[6], 0, (int)ln(bufs[second], c.y)->len);
                split = true;
                active = geo = v[2] == 1;
                split_rows = clamp(v[3], 0, 1000);
                other_buf = bufs[second];
                other = (View){.c = c, .an = c, .want = -1, .follow = true, .top = imax(v[7], 0)};
            }
        }
    }
    fclose(f);
    if (missing)
        say(true, "%d file%s opened again; %d no longer exist%s.", count, count == 1 ? "" : "s", missing, missing == 1 ? "s" : "");
    else
        say(false, "%d file%s opened again.", count, count == 1 ? "" : "s");
}

static void cmd_close(void)
{
    Buf *b = cur();
    if (!may_close(b))
        return;
    history_note(b);
    backup_remove(b);
    memmove(bufs + curbuf, bufs + curbuf + 1, (size_t)(nbuf - curbuf - 1) * sizeof *bufs);
    nbuf--;
    if (!nbuf)
        bufs[nbuf++] = buf_new();
    set_cur(imin(curbuf, nbuf - 1));
    leave_buf(b, cur());
    buf_free(b);
}

static void cmd_reload(void)
{
    Buf *b = cur();
    if (!b->path) {
        say(false, "This text has not been saved to a file yet.");
        return;
    }
    int r = buf_reload(b);
    if (r < 0)
        oops("Cannot read the file again", b->path);
    else
        say(false, r ? "Read again. Ctrl+Z brings the old text back." : "The text is the same as on the disk.");
    b->follow = true;
}

static void cmd_tail(void)
{
    Buf *b = cur();
    if (b->tail) {
        b->tail = false;
        return;
    }
    if (!b->path || !b->exists || is_dirty(b)) {
        say(true, "Save the file first. Only a saved file can be followed.");
        return;
    }
    b->tail = true;
    clear_sel(b);
    to_end(&b->c, b);
    moved_cursor(b);
    say(false, "New lines are shown until you edit the file.");
}

static void next_change(bool backward)
{
    Buf *b = cur();
    hunks_update(b, true);
    if (!b->nhunk) {
        say(false, b->base == BASE_NONE ? "This text has not been saved to a file yet." : "Nothing has changed since the last save.");
        return;
    }
    int n = b->nhunk, i = 0;
    while (i < n && imin(b->hunk[i].b, b->n - 1) <= b->c.y)
        i++;
    if (backward) {
        while (i > 0 && imin(b->hunk[i - 1].b, b->n - 1) >= b->c.y)
            i--;
        i += n - 1;
    }
    i %= n;
    set_pos(b, b->hunk[i].b, 0);
    clear_sel(b);
    moved_cursor(b);
    say(false, "Change %d of %d", i + 1, n);
}

/* Puts the old text of one difference back. */
static void restore_hunk(Buf *b, const Buf *o, Hunk h)
{
    Pos s = {h.b, 0}, e;
    Str t = {0};
    bool next = h.b + h.bn < b->n, prev = !next && h.b > 0;
    if (next)
        e = (Pos){h.b + h.bn, 0};
    else
        to_end(&e, b);
    if (prev)
        s = (Pos){h.b - 1, (int)ln(b, h.b - 1)->len};
    for (int i = 0; i < h.an; i++) {
        const Line *l = ln(o, h.a + i);
        if (prev || (!next && i))
            str_add(&t, "\n", 1);
        str_add(&t, l->s, l->len);
        if (next)
            str_add(&t, "\n", 1);
    }
    set_pos(b, h.b, 0);
    group_begin(b);
    ed_delete(b, s, e, JOIN_NONE);
    ed_insert(b, s, t.s, t.n, JOIN_NONE);
    group_end(b);
    free(t.s);
    set_pos(b, h.b, 0);
    edited(b);
}

typedef struct {
    int kind; /* '@' title, ' ' the same, '-' old, '+' new */
    int y, h; /* line, hunk */
} DRow;

static void row_add(DRow **r, int *n, int kind, int y, int h)
{
    if (!(*n & (*n - 1)))
        *r = xrealloc(*r, (size_t)(*n ? *n * 2 : 1) * sizeof **r);
    (*r)[(*n)++] = (DRow){kind, y, h};
}

static DRow *diff_rows(const Buf *b, const Hunk *h, int nh, int *count)
{
    DRow *r = NULL;
    int n = 0, seen = 0;
    for (int i = 0; i < nh; i++) {
        int end = h[i].b + h[i].bn, stop = i + 1 < nh ? h[i + 1].b : b->n;
        row_add(&r, &n, '@', 0, i);
        for (int y = imax(seen, h[i].b - 2); y < h[i].b; y++)
            row_add(&r, &n, ' ', y, i);
        for (int y = h[i].a; y < h[i].a + h[i].an; y++)
            row_add(&r, &n, '-', y, i);
        for (int y = h[i].b; y < end; y++)
            row_add(&r, &n, '+', y, i);
        for (seen = end; seen < imin(end + 2, stop); seen++)
            row_add(&r, &n, ' ', seen, i);
    }
    *count = n;
    return r;
}

static void hunk_title(char *o, size_t cap, Hunk h)
{
    const char *what = !h.an ? "added" : !h.bn ? "deleted" : "changed";
    if (!h.bn)
        snprintf(o, cap, "%d line%s deleted at line %d", h.an, h.an == 1 ? "" : "s", h.b + 1);
    else if (h.bn == 1)
        snprintf(o, cap, "Line %d %s", h.b + 1, what);
    else
        snprintf(o, cap, "Lines %d-%d %s", h.b + 1, h.b + h.bn, what);
}

/* A line in a list; bytes from..to of hit[] are drawn as matches. */
static void put_line(int x, int y, int w, int left, const Line *l, int color, const int (*hit)[2], int nhit)
{
    for (int i = 0, v = 0, m = 0; i < (int)l->len && v < left + w;) {
        uint32_t c;
        while (m < nhit && hit[m][1] <= i)
            m++;
        int at = m < nhit && hit[m][0] <= i ? A_MATCH : color;
        i += dec(l->s + i, (int)l->len - i, &c);
        int v2 = advance(c, v);
        if (v2 > v && (c == '\t' || v < left || v2 > left + w)) {
            for (int k = imax(v, left); k < imin(v2, left + w); k++)
                put(x + k - left, y, ' ', at);
        } else if (v2 > v) {
            put_char(x + v - left, y, c, at, at);
        }
        v = v2;
    }
}

/* Lists that fill the screen: changes, filtered lines and results of a folder. */
static void view_frame(const char *title, int y, int rows, int sel, int n)
{
    draw_box(0, 1, W, H - 2, A_BORDER, NULL);
    int tw = imin(str_width(title), W - 8);
    if (tw > 0) {
        put((W - tw) / 2 - 1, 1, ' ', A_TITLE);
        put((W - tw) / 2 + tw, 1, ' ', A_TITLE);
        put_path((W - tw) / 2, 1, title, A_TITLE, tw);
    }
    if (n > rows && rows > 1)
        put(W - 1, y + thumb_pos(rows, sel, n - 1), glyph(0x2588, '#'), A_THUMB);
}

/* Keys and mouse of a list whose rows start at y; *go: a row was chosen. */
static bool list_key(const Ev *e, int y, int rows, int n, int *sel, int *top, bool *go)
{
    int s = imax(*sel, 0), t = *top;
    bool ctrl = e->mod & CTRL;
    *go = false;
    if (e->key == K_MOUSE) {
        if (e->m == M_WHEELUP || e->m == M_WHEELDOWN)
            s = t = clamp(t + (e->m == M_WHEELUP ? -3 : 3), 0, n - 1);
        else if (e->m == M_DOWN && e->my >= y && e->my < y + rows && t + e->my - y < n) {
            s = t + e->my - y;
            *go = e->clicks == 2;
        } else
            return false;
    } else if (e->key == K_UP)
        s--;
    else if (e->key == K_DOWN)
        s++;
    else if (e->key == K_PGUP)
        s -= rows, t -= rows;
    else if (e->key == K_PGDN)
        s += rows, t += rows;
    else if (e->key == K_HOME && ctrl)
        s = 0;
    else if (e->key == K_END && ctrl)
        s = n - 1;
    else if (e->key == K_ENTER)
        *go = n > 0;
    else
        return false;
    *sel = clamp(s, 0, n - 1);
    *top = t;
    return true;
}

/* Shows how the text differs from the file on the disk. */
static void cmd_changes(void)
{
    Buf *b = cur(), *o = b->path ? buf_load(b->path) : NULL;
    if (!b->path || (o && !o->exists)) {
        say(false, b->path ? "The file is not on the disk." : "This text has not been saved to a file yet.");
        buf_free(o);
        return;
    }
    if (!o) {
        oops("Cannot read the file", b->path);
        return;
    }
    uint64_t *old = hash_lines(o, 0, o->n);
    Hunk *h = NULL;
    DRow *r = NULL;
    int nh = 0, nr = 0, sel = -1, top = 0, left = 0;
    bool fresh = true;
    for (;;) {
        if (fresh) { /* compare */
            uint64_t *now = hash_lines(b, 0, b->n);
            free(h);
            free(r);
            h = diff(old, o->n, now, b->n, &nh);
            r = diff_rows(b, h, nh, &nr);
            free(now);
            if (!nh) {
                struct stat st;
                if (stat(b->path, &st) == 0 && !disk_differs(b, &st) && b->latin1 == o->latin1 && b->crlf == o->crlf) {
                    b->saved = b->upos; /* there is nothing to save */
                    b->meta_dirty = false;
                }
                say(false, b->crlf != o->crlf ? "Only the line endings have changed." : "The text is the same as on the disk.");
                break;
            }
            if (sel < 0) /* start from the change nearest to the cursor */
                for (int i = sel = 0; i < nr; i++)
                    if (r[i].kind == '@' && h[r[i].h].b <= b->c.y)
                        sel = top = i;
            fresh = false;
        }
        int rows = imax(H - 4, 1), w = imax(W - 2, 1);
        sel = clamp(sel, 0, nr - 1);
        top = clamp(top, sel - rows + 1, sel);
        top = clamp(top, 0, nr - rows);
        if (!input_pending()) {
            char t[PATH_MAX + 100];
            int add = 0, del = 0;
            for (int i = 0; i < nh; i++)
                add += h[i].bn, del += h[i].an;
            snprintf(t, sizeof t, "Changes in %s: +%d -%d", base_name(b->path), add, del);
            draw_all(-1, "Enter=Go there  R=Restore the old text  Tab=Next change  Esc=Close");
            view_frame(t, 2, rows, sel, nr);
            for (int i = 0; i < rows; i++) {
                int y = 2 + i;
                if (top + i >= nr) {
                    fill(1, y, w, 1, ' ', A_TEXT);
                    continue;
                }
                const DRow *d = &r[top + i];
                int at = d->kind == '+' ? A_ADD : d->kind == '-' ? A_DEL : d->kind == '@' ? A_TITLE : A_TEXT;
                if (top + i == sel)
                    at = A_SEL;
                fill(1, y, w, 1, ' ', at);
                if (d->kind == '@') {
                    hunk_title(t, sizeof t, h[d->h]);
                    put_str(2, y, t, at, w - 1);
                    continue;
                }
                if (d->kind != '-') {
                    snprintf(t, sizeof t, "%6d", d->y + 1);
                    put_str(1, y, t, top + i == sel ? A_SEL : A_NUM, w);
                }
                put(8, y, (uint32_t)d->kind, at);
                if (w > 10)
                    put_line(10, y, w - 9, left, ln(d->kind == '-' ? o : b, d->y), at, NULL, 0);
            }
            curx = -1;
            screen_flush();
        }
        Ev e;
        get_event(&e);
        bool go, next = e.key == 9 || e.key == 'n', prev = e.key == K_BTAB || e.key == 'p';
        if (e.key == K_ESC || e.key == CT('c') || e.key == CT('q') || e.key == 'q')
            break;
        list_key(&e, 2, rows, nr, &sel, &top, &go);
        if (go) {
            const DRow *d = &r[sel];
            set_pos(b, d->kind == '+' || d->kind == ' ' ? d->y : h[d->h].b, 0);
            clear_sel(b);
            moved_cursor(b);
            break;
        }
        switch (e.key) {
        case K_HOME: sel = 0; break;
        case K_END: sel = nr - 1; break;
        case K_LEFT: left = imax(left - 8, 0); break;
        case K_RIGHT: left += 8; break;
        case 'r':
        case 'R':
            restore_hunk(b, o, h[r[sel].h]);
            while (sel > 0 && r[sel].kind != '@')
                sel--;
            fresh = true;
            break;
        default: break;
        }
        if (next || prev) {
            int i = sel;
            while (prev && i > 0 && r[i].kind != '@') /* first the title of this one */
                i--;
            if (i == sel || next)
                do
                    i += next ? 1 : -1;
                while (i >= 0 && i < nr && r[i].kind != '@');
            if (i >= 0 && i < nr)
                sel = top = i;
        }
    }
    free(old);
    free(h);
    free(r);
    buf_free(o);
}

/* the column that a match at byte x of a long line needs at the left edge */
static int match_left(const Line *l, int x, int w)
{
    int v = x_to_col(l, x);
    return v > w - 12 ? v - w / 3 : 0;
}

/* a row of check boxes; at[] gets their places */
static void put_checks(int x, int y, const char *const *label, bool *const *on, int n, int *at)
{
    for (int i = 0; i < n; i++) {
        at[i] = x;
        x += put_str(x, y, *on[i] ? "[x] " : "[ ] ", A_BORDER, 4);
        x += put_hot(x, y, label[i], A_BORDER, A_CTRL) + 2;
    }
    at[n] = x;
}

/* Shows only the lines that match, while the text is typed.  When the file is
 * followed, new lines appear here too. */
static bool opt_not;

static bool line_wanted(const Buf *b, int y, bool ready)
{
    const Line *l = ln(b, y);
    int len;
    if (y && y == b->n - 1 && !l->len) /* there is no line after the last line break */
        return false;
    if (!f_find.n)
        return true;
    if (!ready)
        return false;
    bool is = l->len && (opt_regex || (int)l->len >= nneedle) && next_match(line_text(l), (int)l->len, 0, &len, NULL) >= 0;
    return is != opt_not;
}

static void cmd_filter(void)
{
    static const char *const LABEL[] = {"&Match case", "&Whole word", "&Regular expression", "&Lines without it"};
    static bool *const CHECK[] = {&opt_case, &opt_word, &opt_regex, &opt_not};
    enum { TOP = 4 };
    Buf *b = cur();
    int *hit = NULL, n = 0, cap = 0, at = 0, sel = -1, top = 0, home = b->c.y, box[LEN(LABEL) + 1];
    uint32_t inner = b->inner, changes = b->changes;
    bool stop = false, ready;
    int lines = b->n;
    find_default(b);
    while (!stop) {
        ready = search_prepare();
        int64_t end = now_ms() + 40;
        for (; at < b->n; at++) {
            if ((at & 255) == 255 && now_ms() > end)
                break;
            if (!line_wanted(b, at, ready))
                continue;
            if (n == cap)
                hit = xrealloc(hit, (size_t)(cap = cap * 2 + 256) * sizeof *hit);
            hit[n++] = at;
        }
        int rows = imax(H - 2 - TOP, 1), s = sel;
        if (s < 0) { /* nothing chosen yet: the line nearest to the cursor, or the newest one */
            int lo = 0, hi = n;
            while (lo < hi) {
                int k = (lo + hi) / 2;
                if (hit[k] < home)
                    lo = k + 1;
                else
                    hi = k;
            }
            s = b->tail || lo == n ? n - 1 : lo;
            top = s - rows / 2;
        }
        s = clamp(s, 0, n - 1);
        top = clamp(clamp(top, s - rows + 1, s), 0, n - rows);
        if (!input_pending()) {
            char t[PATH_MAX + 100];
            snprintf(t, sizeof t, "%s: %d of %d lines%s", base_name(title_of(b)), n, b->n - (b->n > 1 && !ln(b, b->n - 1)->len),
                     at < b->n ? "..." : "");
            draw_all(-1, f_find.n && opt_regex && !ready ? rx_error
                                                         : "Enter=Go there  ^N=Make a new file  Esc=Close");
            view_frame(t, TOP, rows, s, n);
            curx = -1;
            put_str(2, 2, "Show lines with: ", A_BORDER, W - 3);
            if (W > 24)
                field_draw(&f_find, 19, 2, W - 21, true);
            put_checks(2, 3, LABEL, CHECK, LEN(LABEL), box);
            for (int i = 0; i < rows && top + i < n; i++) {
                int y = hit[top + i], c = top + i == s ? A_SEL : A_TEXT;
                const Line *l = ln(b, y);
                fill(1, TOP + i, W - 2, 1, ' ', c);
                snprintf(t, sizeof t, "%7d", y + 1);
                put_str(1, TOP + i, t, c == A_SEL ? c : A_NUM, W - 2);
                nmatch = 0;
                if (ready && !opt_not)
                    line_matches(l);
                if (W > 12)
                    put_line(9, TOP + i, W - 10, nmatch ? match_left(l, match[0][0], W - 10) : 0, l, c, (const int (*)[2])match,
                             nmatch);
            }
            put(W - 1, H - 2, glyph(0x2518, '+'), A_BORDER);
            screen_flush();
        }
        if (at < b->n && !input_pending() && input_wait(0) != 1)
            continue; /* go on with the search */
        Ev e;
        in_editor = b->tail; /* the file is watched here as well */
        get_event(&e);
        in_editor = false;
        if (b->inner != inner || b->n < lines) {
            at = n = 0;
        } else if (b->changes != changes) { /* new lines at the end; the last one may have become longer */
            at = imin(at, lines - 1);
            while (n && hit[n - 1] >= at)
                n--;
        }
        if (b->changes != changes) {
            if (sel >= 0 && b->c.y == b->n - 1 && s == n - 1)
                sel = -1;
            inner = b->inner, changes = b->changes, lines = b->n;
            continue;
        }
        if (e.key == K_ESC || e.key == CT('c') || e.key == CT('q'))
            break;
        bool go = false, fresh = false;
        if (e.key == K_ENTER || e.key == CT('n')) {
            if (at < b->n) { /* wait for all lines */
                for (; at < b->n; at++)
                    if (line_wanted(b, at, ready)) {
                        if (n == cap)
                            hit = xrealloc(hit, (size_t)(cap = cap * 2 + 256) * sizeof *hit);
                        hit[n++] = at;
                    }
                unread_key();
                continue;
            }
        }
        if (e.key == CT('n')) {
            if (!n || nbuf == MAXBUF)
                continue;
            Str t = {0};
            for (int i = 0; i < n; i++) {
                const Line *l = ln(b, hit[i]);
                str_add(&t, l->s, l->len);
                str_add(&t, "\n", 1);
            }
            Buf *o = buf_new();
            o->lang = b->lang;
            add_buf(o);
            insert_text(o, t.s, t.n, JOIN_NONE);
            set_pos(o, 0, 0);
            free(t.s);
            say(false, "The lines are in a new file.");
            break;
        }
        if (e.key == K_MOUSE && e.m == M_DOWN && e.my == 3) {
            for (int i = 0; i < LEN(LABEL); i++)
                if (e.mx >= box[i] && e.mx < box[i + 1] - 2)
                    *CHECK[i] = !*CHECK[i], fresh = true;
        } else if (e.mod & ALT) {
            for (int i = 0; i < LEN(LABEL); i++)
                if (hot_letter(LABEL[i]) == e.key)
                    *CHECK[i] = !*CHECK[i], fresh = true;
        } else if (list_key(&e, TOP, rows, n, &s, &top, &go)) {
            sel = s;
            stop = go;
        } else if (e.key != K_MOUSE && e.key != K_RESIZE) {
            char old[sizeof f_find.s];
            memcpy(old, f_find.s, (size_t)f_find.n + 1);
            field_key(&f_find, &e);
            fresh = strcmp(old, f_find.s) != 0;
        }
        if (fresh) {
            at = n = 0;
            sel = -1;
        }
        if (go) {
            int x = 0, len;
            const Line *l = ln(b, hit[s]);
            clear_sel(b);
            if (ready && !opt_not && (x = next_match(line_text(l), (int)l->len, 0, &len, NULL)) >= 0)
                select_match(b, (Pos){hit[s], x}, len);
            set_pos(b, hit[s], b->sel ? b->c.x : 0);
            moved_cursor(b);
            show_matches = ready && !opt_not;
        }
    }
    free(hit);
}

/* Find in Folder.  The search goes on in short steps, so that the results can
 * be used while it is still running. */
typedef struct {
    int   file, line, x, len; /* line -1: the name of the file */
    char *s;                  /* the text around the match */
    int   n;
} GRow;

#define MAX_ROWS 20000
#define MAX_FILE ((off_t)256 << 20) /* larger files are skipped */

static struct {
    char   root[PATH_MAX], pat[256];
    char **todo; /* directories */
    int    ntodo, todocap;
    char **queue; /* files of the present directory */
    int    nqueue, queuecap, at;
    char **file; /* files with matches */
    int    nfile, filecap;
    GRow  *row;
    int    n, cap, hits, seen, skipped;
    bool   full, used;
    int    sel, top;
    Field  find;
    bool   match_case, word, regex;
} gs;

static void name_add(char ***a, int *n, int *cap, char *s)
{
    if (*n == *cap)
        *a = xrealloc(*a, (size_t)(*cap = *cap * 2 + 64) * sizeof **a);
    (*a)[(*n)++] = s;
}

static void folder_clear(void)
{
    while (gs.ntodo)
        free(gs.todo[--gs.ntodo]);
    while (gs.at < gs.nqueue)
        free(gs.queue[gs.at++]);
    while (gs.nfile)
        free(gs.file[--gs.nfile]);
    for (int i = 0; i < gs.n; i++)
        free(gs.row[i].s);
    gs.n = gs.hits = gs.seen = gs.skipped = gs.nqueue = gs.at = 0;
    gs.full = gs.used = false;
}

static bool folder_done(void) { return gs.full || (gs.at == gs.nqueue && !gs.ntodo); }

static bool name_wanted(const char *name)
{
    char t[sizeof gs.pat], *save = NULL;
    bool any = false;
    memcpy(t, gs.pat, sizeof t);
    for (char *q = strtok_r(t, " ,;", &save); q; q = strtok_r(NULL, " ,;", &save)) {
        if (fnmatch(q, name, 0) == 0)
            return true;
        any = true;
    }
    return !any;
}

static int name_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void folder_dir(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) {
        gs.skipped++;
        return;
    }
    int old = gs.ntodo;
    gs.nqueue = gs.at = 0;
    for (struct dirent *e; (e = readdir(d));) {
        const char *s = e->d_name;
        struct stat st;
        if (!strcmp(s, ".") || !strcmp(s, "..") || fstatat(dirfd(d), s, &st, AT_SYMLINK_NOFOLLOW) != 0)
            continue;
        size_t n = strlen(dir) + strlen(s) + 2;
        char *t = xmalloc(n);
        snprintf(t, n, "%s%s%s", dir, dir[strlen(dir) - 1] == '/' ? "" : "/", s);
        if (S_ISDIR(st.st_mode) && strcmp(s, ".git") && strcmp(s, ".hg") && strcmp(s, ".svn") && strcmp(t, "/proc") &&
            strcmp(t, "/sys") && strcmp(t, "/dev"))
            name_add(&gs.todo, &gs.ntodo, &gs.todocap, t);
        else if (S_ISREG(st.st_mode) && st.st_size && name_wanted(s))
            name_add(&gs.queue, &gs.nqueue, &gs.queuecap, t);
        else
            free(t);
    }
    closedir(d);
    if (gs.nqueue)
        qsort(gs.queue, (size_t)gs.nqueue, sizeof *gs.queue, name_cmp);
    int n = gs.ntodo - old;
    if (n)
        qsort(gs.todo + old, (size_t)n, sizeof *gs.todo, name_cmp);
    for (int i = 0; i < n / 2; i++) { /* the last one is taken first */
        char *t = gs.todo[old + i];
        gs.todo[old + i] = gs.todo[gs.ntodo - 1 - i];
        gs.todo[gs.ntodo - 1 - i] = t;
    }
}

static void row_new(GRow g)
{
    if (gs.n == gs.cap)
        gs.row = xrealloc(gs.row, (size_t)(gs.cap = gs.cap * 2 + 256) * sizeof *gs.row);
    gs.row[gs.n++] = g;
}

/* A quick look at the whole file: most of them do not have the text at all. */
static bool may_match(const char *s, size_t n)
{
    if (opt_regex || n > (size_t)INT_MAX / 2)
        return true;
    for (int i = 0; i < nneedle; i++)
        if (needle[i] & 0x80) /* the file can be Latin-1 */
            return true;
    if (opt_case)
        return memmem(s, n, needle, (size_t)nneedle) != NULL;
    if (folded.cap <= n) {
        folded.cap = n * 2 + 1;
        folded.s = xrealloc(folded.s, folded.cap);
    }
    fold(folded.s, s, (int)n);
    return memmem(folded.s, n, needle, (size_t)nneedle) != NULL;
}

static void folder_file(char *path)
{
    struct stat st;
    char *s = NULL;
    size_t n = 0;
    Buf *b = NULL, *own = NULL;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NOFOLLOW | O_NONBLOCK);
    bool ok = fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    for (int i = 0; ok && i < nbuf; i++) /* an open file: the text in the editor */
        if (bufs[i]->exists && bufs[i]->dev == st.st_dev && bufs[i]->ino == st.st_ino)
            b = bufs[i];
    if (!b && ok) {
        ok = st.st_size <= MAX_FILE && read_all(fd, (size_t)st.st_size, &s, &n);
        if (ok && (memchr(s, 0, n < 8192 ? n : 8192) || !may_match(s, n))) { /* not text, or nothing here */
            free(s);
        } else if (ok) {
            b = own = buf_new();
            ok = buf_fill(b, s, n, false);
        }
    }
    if (fd >= 0)
        close(fd);
    gs.seen++;
    gs.skipped += !ok;
    bool first = true;
    for (int y = 0; ok && b && y < b->n && !gs.full; y++) {
        const Line *l = ln(b, y);
        int len, x;
        if (!l->len || (!opt_regex && (int)l->len < nneedle) ||
            (x = next_match(line_text(l), (int)l->len, 0, &len, NULL)) < 0)
            continue;
        if (first) {
            name_add(&gs.file, &gs.nfile, &gs.filecap, path);
            row_new((GRow){gs.nfile - 1, -1, 0, 0, NULL, 0});
            first = false;
        }
        int from = 0, to = (int)l->len;
        if (x > 200) /* a part of a long line */
            for (from = x - 100; (l->s[from] & 0xc0) == 0x80; from--)
                ;
        else
            while (from < x && (l->s[from] == ' ' || l->s[from] == '\t'))
                from++;
        if (to - from > 1000)
            for (to = from + 1000; (l->s[to] & 0xc0) == 0x80; to--)
                ;
        row_new((GRow){gs.nfile - 1, y, x, len, memcpy(xmalloc((size_t)(to - from)), l->s + from, (size_t)(to - from)), to - from});
        gs.hits++;
        gs.full = gs.n >= MAX_ROWS;
    }
    if (first)
        free(path);
    buf_free(own);
}

static void folder_step(int ms)
{
    int64_t end = now_ms() + ms;
    while (!folder_done() && (ms < 0 || now_ms() < end)) {
        if (gs.at < gs.nqueue) {
            folder_file(gs.queue[gs.at++]);
        } else {
            char *d = gs.todo[--gs.ntodo];
            folder_dir(d);
            free(d);
        }
    }
}

static const char *folder_name(int i) /* without the folder that was searched */
{
    const char *s = gs.file[i];
    size_t n = strlen(gs.root);
    return !strncmp(s, gs.root, n) ? s + n + (s[n] == '/') : s;
}

static bool open_path(const char *path, int line);

static void folder_results(void)
{
    if (!gs.used) {
        say(false, "There are no results yet. Alt+G searches in a folder.");
        return;
    }
    /* the search text of the results is the present one again, also for F3 */
    f_find = gs.find;
    opt_case = gs.match_case, opt_word = gs.word, opt_regex = gs.regex;
    for (;;) {
        search_prepare();
        folder_step(40);
        int rows = imax(H - 4, 1);
        gs.sel = clamp(gs.sel, 0, gs.n - 1);
        gs.top = clamp(clamp(gs.top, gs.sel - rows + 1, gs.sel), 0, gs.n - rows);
        if (!input_pending()) {
            char t[PATH_MAX * 2 + 100];
            snprintf(t, sizeof t, "%.40s: %d line%s in %d of %d files%s", f_find.s, gs.hits, gs.hits == 1 ? "" : "s", gs.nfile,
                     gs.seen, gs.full ? ", stopped here" : folder_done() ? "" : "...");
            draw_all(-1, "Enter=Open  Tab=Next file  Alt+R=List again  Esc=Close");
            view_frame(t, 2, rows, gs.sel, gs.n);
            if (!gs.n && folder_done()) {
                snprintf(t, sizeof t, "Nothing was found in %s", gs.root);
                put_path(3, 3, t, A_TEXT, W - 6);
            }
            for (int i = 0; i < rows && gs.top + i < gs.n; i++) {
                const GRow *g = &gs.row[gs.top + i];
                int y = 2 + i, c = gs.top + i == gs.sel ? A_SEL : g->line < 0 ? A_TITLE : A_TEXT;
                fill(1, y, W - 2, 1, ' ', c);
                if (g->line < 0) {
                    put_path(2, y, folder_name(g->file), c, W - 4);
                    continue;
                }
                snprintf(t, sizeof t, "%7d", g->line + 1);
                put_str(1, y, t, c == A_SEL ? c : A_NUM, W - 2);
                Line l = {.s = g->s, .len = (uint32_t)g->n};
                nmatch = 0;
                line_matches(&l);
                if (W > 12)
                    put_line(9, y, W - 10, nmatch ? match_left(&l, match[0][0], W - 10) : 0, &l, c, (const int (*)[2])match, nmatch);
            }
            curx = -1;
            screen_flush();
        }
        if (!folder_done() && !input_pending() && input_wait(0) != 1)
            continue;
        Ev e;
        get_event(&e);
        if (e.key == K_ESC || e.key == CT('c') || e.key == CT('q') || e.key == 'q')
            return;
        if (playing) /* a macro waits for all results */
            folder_step(-1);
        bool go = false;
        if (e.key == K_HOME || e.key == K_END)
            e.mod |= CTRL;
        if (!list_key(&e, 2, rows, gs.n, &gs.sel, &gs.top, &go) && (e.key == 9 || e.key == K_BTAB)) {
            int i = gs.sel, d = e.key == 9 ? 1 : -1;
            do
                i += d;
            while (i >= 0 && i < gs.n && gs.row[i].line >= 0);
            if (i >= 0 && i < gs.n)
                gs.sel = gs.top = i;
        }
        if (!go || !gs.n)
            continue;
        const GRow *g = &gs.row[gs.sel];
        if (g->line < 0)
            g++;
        struct stat st;
        if (stat(gs.file[g->file], &st) != 0) {
            oops("Cannot open", gs.file[g->file]);
            continue;
        }
        if (!open_path(gs.file[g->file], 0)) {
            if (nbuf < MAXBUF)
                continue;
            return;
        }
        Buf *b = cur();
        clear_sel(b);
        set_pos(b, g->line, 0);
        const Line *l = ln(b, b->c.y);
        int len, x = search_prepare() && l->len ? next_match(line_text(l), (int)l->len, 0, &len, NULL) : -1;
        if (x >= 0) /* it may have changed */
            select_match(b, (Pos){b->c.y, x}, len);
        moved_cursor(b);
        b->top = imax(b->c.y - text_h() / 2, 0);
        b->topx = 0;
        show_matches = true;
        return;
    }
}

static void cmd_folder(void)
{
    static Field dir, pat;
    char d[PATH_MAX];
    Item it[] = {
        {I_FIELD, 3, 2, 60, "&Find:      ", &f_find, NULL, 0},
        {I_FIELD, 3, 4, 60, "&In folder: ", &dir, NULL, 0},
        {I_FIELD, 3, 6, 60, "Fi&les:     ", &pat, NULL, 0},
        {I_LABEL, 15, 7, 0, "such as *.c *.h, or nothing for all files", NULL, NULL, 0},
        {I_CHECK, 3, 9, 0, "&Match upper and lower case", NULL, &opt_case, 0},
        {I_CHECK, 3, 10, 0, "&Whole word", NULL, &opt_word, 0},
        {I_CHECK, 3, 11, 0, "&Regular expression", NULL, &opt_regex, 0},
        {I_BUTTON, 20, 13, 0, "&Search", NULL, NULL, 1},
        {I_BUTTON, 34, 13, 0, "&Cancel", NULL, NULL, -1},
    };
    find_default(cur());
    if (!dir.n) {
        dir_of(cur(), d, sizeof d);
        char *full = realpath(d[0] ? d : ".", NULL);
        field_set(&dir, full ? full : ".");
        free(full);
    }
    for (bool bad = false;;) {
        if (run_form("Find in Folder", 66, 15, it, LEN(it), 0, false) != 1 || !f_find.n) {
            if (bad)
                field_set(&dir, "");
            return;
        }
        path_join(d, sizeof d, ".", dir.n ? dir.s : ".");
        char *full = realpath(d, NULL);
        struct stat st;
        bool ok = full && stat(full, &st) == 0 && S_ISDIR(st.st_mode) && strlen(full) < sizeof gs.root;
        if (!ok) {
            if (full)
                errno = ENOTDIR;
            oops("Cannot search in", dir.s);
            bad = true;
            free(full);
            continue;
        }
        bad = false;
        if (!search_prepare()) {
            free(full);
            char t[300];
            snprintf(t, sizeof t, "The regular expression is not valid:\n%s", rx_error);
            ask("Find in Folder", t, false, "&OK", NULL, NULL, NULL);
            continue;
        }
        folder_clear();
        snprintf(gs.root, sizeof gs.root, "%s", full);
        snprintf(gs.pat, sizeof gs.pat, "%.250s", pat.s);
        name_add(&gs.todo, &gs.ntodo, &gs.todocap, full);
        break;
    }
    gs.used = true;
    gs.sel = gs.top = 0;
    gs.find = f_find;
    gs.match_case = opt_case, gs.word = opt_word, gs.regex = opt_regex;
    folder_results();
}

static void cmd_bookmark(void)
{
    Buf *b = cur();
    int y = b->c.y;
    bool on = !mark_at(b, y);
    if (!mark_set(b, y, on))
        say(true, "There are too many bookmarks.");
    else
        say(false, on ? "Bookmark set. Alt+J goes to the next one, Alt+K to the previous one." : "Bookmark removed.");
}

static void next_bookmark(bool backward)
{
    Buf *b = cur();
    if (!b->nbm) {
        say(false, "There are no bookmarks. Alt+M sets one on this line.");
        return;
    }
    int i = backward ? mark_find(b, b->c.y) - 1 : mark_find(b, b->c.y + 1);
    i = (i + b->nbm) % b->nbm;
    set_pos(b, b->bm[i], 0);
    clear_sel(b);
    moved_cursor(b);
    say(false, "Bookmark %d of %d", i + 1, b->nbm);
}

/* Removes the blanks at the ends of the selected lines, or of all lines. */
static void cmd_trim(void)
{
    Buf *b = cur();
    int first = 0, last = b->n - 1, count = 0;
    if (has_sel(b) || col_on(b))
        sel_lines(b, &first, &last);
    group_begin(b);
    for (int y = first; y <= last; y++) {
        const Line *l = ln(b, y);
        int n = (int)l->len, k = n;
        while (k > 0 && (l->s[k - 1] == ' ' || l->s[k - 1] == '\t'))
            k--;
        if (k == n)
            continue;
        ed_delete(b, (Pos){y, k}, (Pos){y, n}, JOIN_NONE);
        count++;
    }
    group_end(b);
    if (col_on(b))
        clear_sel(b);
    b->c.x = imin(b->c.x, (int)ln(b, b->c.y)->len);
    b->an.x = imin(b->an.x, (int)ln(b, clamp(b->an.y, 0, b->n - 1))->len);
    b->want = -1;
    if (count)
        say(false, "Spaces were removed from the end of %d line%s.", count, count == 1 ? "" : "s");
    else
        say(false, "No line ends with a space.");
}

static void cmd_record(void)
{
    if (playing)
        return;
    if (recording) {
        recording = false;
        macro_cut(macro_mark); /* without the key or the menu that ended it */
        say(false, nmacro ? "Recorded %d keys. F5 plays them." : "No keys were recorded.", nmacro);
    } else {
        recording = true;
        macro_cut(0);
        say(false, "Recording your keys. F9 ends, then F5 plays them.");
    }
}

/* Looks at the keyboard while a macro is being played. */
static bool macro_stopped(void)
{
    static int64_t last;
    int64_t t = now_ms();
    if (t - last < 50)
        return false;
    last = t;
    if (input_wait(0) != 1 || iend <= ipos || (ib[iend - 1] != 27 && ib[iend - 1] != 3)) /* Esc or Ctrl+C */
        return false;
    ipos = iend;
    return true;
}

/* how much text there is after the cursor: lines, and bytes of the line */
static Pos rest(const Buf *b) { return (Pos){b->n - 1 - b->c.y, (int)ln(b, b->c.y)->len - b->c.x}; }

/* Plays the macro; everything it does is one step of undo.  INT_MAX times:
 * until the end of the file or until a search finds nothing more. */
static void cmd_play(int times)
{
    if (playing)
        return;
    if (recording) {
        macro_cut(macro_mark);
        say(true, "End the recording first with F9.");
        return;
    }
    if (!nmacro) {
        say(false, "There is no macro yet. F9 starts recording your keys.");
        return;
    }
    int done = 0;
    bool stopped = false, stuck = false;
    for (int i = 0; i < nbuf; i++) {
        bufs[i]->play_grp = bufs[i]->grp;
        bufs[i]->joinkind = JOIN_NONE;
    }
    playing = true;
    macro_fail = false;
    macro_many = times > 1;
    while (done < times && !macro_fail && !stopped && !stuck && !quitting) {
        Buf *b = cur();
        int id = b->id;
        Pos r = rest(b);
        uint32_t changes = b->changes;
        for (macro_at = 0; macro_at < nmacro && !macro_fail && !stopped && !quitting;) {
            Ev e;
            get_event(&e);
            handle(&e);
            stopped = macro_stopped();
        }
        done += macro_at == nmacro || (cur() == b && b->changes != changes); /* the last time can end early */
        stuck = times == INT_MAX && !macro_fail && (cur()->id != id || pos_cmp(rest(cur()), r) >= 0);
    }
    playing = macro_many = false;
    for (int i = 0; i < nbuf; i++) {
        Buf *b = bufs[i];
        for (int k = b->upos - 1; k >= 0 && b->op[k].grp > b->play_grp; k--)
            b->op[k].grp = b->play_grp + 1;
        b->joinkind = JOIN_NONE;
    }
    if (stopped)
        say(true, "Stopped. Ctrl+Z takes back what the macro did.");
    else if (stuck && done == 1)
        say(true, "Played once: the macro does not move toward the end of the file.");
    else if (times > 1)
        say(false, "Played %d time%s. Ctrl+Z takes it all back.", done, done == 1 ? "" : "s");
}

static void cmd_play_many(void)
{
    static Field f;
    Item it[] = {
        {I_FIELD, 3, 2, 34, "How many &times: ", &f, NULL, 0},
        {I_BUTTON, 5, 4, 0, "&Play", NULL, NULL, 1},
        {I_BUTTON, 15, 4, 0, "To the &End", NULL, NULL, 2},
        {I_BUTTON, 31, 4, 0, "&Cancel", NULL, NULL, -1},
    };
    if (playing || recording || !nmacro) {
        cmd_play(1); /* tells what is wrong */
        return;
    }
    f.all = f.n > 0;
    int r = run_form("Play Macro", 44, 6, it, LEN(it), 0, false), n = r == 1 ? atoi(f.s) : 0;
    if (r == 2)
        cmd_play(INT_MAX);
    else if (n > 0)
        cmd_play(n);
}

static void cmd_exit(void)
{
    for (int i = 0; i < nbuf; i++)
        if (is_dirty(bufs[i])) {
            set_cur(i);
            if (!may_close(bufs[i]))
                return;
        }
    quitting = true;
}

static void cmd_help(void)
{
    static const char *const T[] = {
        "Menus",
        "  Esc or F10       open the menu bar, then arrows or a letter",
        "  Alt+F, Alt+E...  open a menu directly",
        "  Mouse            menus, cursor, selection, scroll bar",
        "  Ctrl+P           find a command or a file by its name",
        "",
        "Files",
        "  Ctrl+N  new      Ctrl+O  open     Ctrl+S  save",
        "  Ctrl+W  close    F6      next     Ctrl+Q  exit",
        "",
        "Windows",
        "  F4               two windows, or one again",
        "  F7               go to the other window",
        "  Alt+Z            wrap long lines",
        "  Alt+I            show tabs, and spaces at the ends of lines",
        "",
        "Selecting and editing",
        "  Shift+arrows     select text. If your terminal does not support",
        "                   this, press F8 and then use the arrows.",
        "  Ctrl+A  all      Ctrl+X  cut      Ctrl+C  copy",
        "  Ctrl+V  paste    Ctrl+Z  undo     Ctrl+Y  redo",
        "  Ctrl+K  delete the line           Ctrl+D  duplicate the line",
        "  Alt+Up, Alt+Down move the line or the selected lines",
        "  Ctrl+/           make the lines comments, or text again",
        "  Tab and Shift+Tab indent the selected lines",
        "  Alt+Shift+arrows, or Alt+B and then arrows",
        "                   select a block between two columns. What you type",
        "                   goes to all of its lines. Esc ends.",
        "  Ins              insert or overwrite",
        "",
        "Moving",
        "  Ctrl+arrows      by word          Home, End     line",
        "  PgUp, PgDn       by page          Ctrl+Home/End file",
        "  Ctrl+G           go to a line     Ctrl+B  matching bracket",
        "  Alt+M            set a bookmark   Alt+J, Alt+K  next, previous",
        "",
        "Searching",
        "  Ctrl+F  find     F3  next         Shift+F3  previous",
        "  Ctrl+R  replace  Esc removes the colors of the matches",
        "  Regular expressions: . any character, [a-z] a set, \\d a digit,",
        "  * + ? repeat, ^ $ ends of the line, (...) a group, a|b either.",
        "  In the replacement \\1 is the first group and \\n a new line.",
        "  Alt+L            show only the lines that have the text",
        "  Alt+G            find in all files of a folder",
        "  Alt+R            the results of the folder again",
        "",
        "Changes since the last save",
        "  The left edge shows them: + a new line, ~ a changed line,",
        "  - lines were deleted above this one.",
        "  Alt+C  show them, and take back single changes",
        "  Alt+N  next change                Alt+P  previous change",
        "",
        "Macros",
        "  F9  start recording your keys, and F9 again to end",
        "  F5  play them    Tools, Play Many Times repeats them.",
        "  All that a macro did is one step of undo.",
        "",
        "Clipboard",
        "  Copied text also goes to the clipboard of your own computer if",
        "  the terminal allows it (OSC 52). Paste from your computer with",
        "  the paste key of the terminal, usually Ctrl+Shift+V. Hold Shift",
        "  to select with the mouse as the terminal does.",
    };
    show_text("Help", T, LEN(T), 72);
}

static bool cmd_enabled(int c)
{
    const Buf *b = cur();
    switch (c) {
    case C_UNDO: return b->upos > 0;
    case C_REDO: return b->upos < b->nop;
    case C_CUT: case C_COPY: case C_DELETE: return has_sel(b) || (col_on(b) && b->ca != b->cc);
    case C_PASTE: return clip.n > 0;
    case C_NEXT: case C_PREV: return f_find.n > 0;
    case C_NEXTFILE: return nbuf > 1;
    case C_PLAY: case C_PLAYN: return nmacro > 0 && !recording;
    case C_NEXTMARK: case C_PREVMARK: case C_NOMARKS: return b->nbm > 0;
    case C_RESULTS: return gs.used;
    case C_LAST: return session_exists();
    case C_RELOAD: return b->path != NULL;
    default: return true;
    }
}

static void cmd_palette(void);
static void cmd_theme(void);

static void run_cmd(int c)
{
    Buf *b = cur();
    char p[PATH_MAX], d[PATH_MAX];
    if (c != C_MARK)
        b->joinkind = JOIN_NONE;
    if (col_on(b))
        switch (c) { /* the commands that a block survives */
        case C_CUT: case C_COPY: case C_PASTE: case C_DELETE: case C_LINEUP: case C_LINEDOWN: case C_COMMENT: case C_TRIM:
        case C_COLUMN: case C_PALETTE: case C_SAVE: case C_BLANKS: case C_MARKS: case C_NUMBERS: case C_SYNTAX: case C_HELP:
            break;
        default: clear_sel(b); break;
        }
    switch (c) {
    case C_NEW:
        if (nbuf == MAXBUF)
            say(true, "Too many open files");
        else
            add_buf(buf_new());
        break;
    case C_OPEN:
        dir_of(b, d, sizeof d);
        if (file_dialog(false, d, NULL, p, sizeof p))
            open_path(p, 0);
        break;
    case C_SAVE: save_buf(b, false); break;
    case C_SAVEAS: save_buf(b, true); break;
    case C_CLOSE: cmd_close(); break;
    case C_EXIT: cmd_exit(); break;
    case C_UNDO:
    case C_REDO:
        if (!(c == C_UNDO ? do_undo(b) : do_redo(b)))
            say(false, c == C_UNDO ? "Nothing to undo" : "Nothing to redo");
        edited(b);
        break;
    case C_CUT:
        if (copy_sel(b))
            delete_sel(b);
        break;
    case C_COPY:
        if (copy_sel(b))
            say(false, "Copied");
        break;
    case C_PASTE:
        if (clip.n)
            paste_text(b, clip.s, clip.n, clip_cols);
        else
            say(false, "The clipboard is empty. Use the paste key of your terminal for text from elsewhere.");
        break;
    case C_DELETE: delete_sel(b); break;
    case C_SELALL:
        b->an = (Pos){0, 0};
        set_pos(b, b->n - 1, INT_MAX);
        b->sel = true;
        b->mark = b->col = false;
        b->follow = false;
        break;
    case C_MARK:
        if (b->mark) {
            b->mark = false;
        } else {
            b->an = b->c;
            b->col = false;
            b->sel = b->mark = true;
            say(false, "Move to select, then Ctrl+C, Ctrl+X or Del. F8 ends.");
        }
        break;
    case C_COLUMN:
        if (col_on(b)) {
            clear_sel(b);
        } else if (col_start(b)) {
            b->mark = true;
            say(false, "Move to select a block. Then type, or use Ctrl+C, Ctrl+X or Del. Esc ends.");
        }
        break;
    case C_TRIM: cmd_trim(); break;
    case C_PALETTE: cmd_palette(); break;
    case C_FILTER: cmd_filter(); break;
    case C_FOLDER: cmd_folder(); break;
    case C_RESULTS: folder_results(); break;
    case C_SETMARK: cmd_bookmark(); break;
    case C_NEXTMARK: case C_PREVMARK: next_bookmark(c == C_PREVMARK); break;
    case C_NOMARKS:
        say(false, "%d bookmark%s removed.", b->nbm, b->nbm == 1 ? "" : "s");
        b->nbm = 0;
        break;
    case C_LAST: session_open(); break;
    case C_SESSION: cfg.session = !cfg.session; config_save(); break;
    case C_BLANKS: cfg.blanks = !cfg.blanks; config_save(); break;
    case C_DELLINE: delete_line(b); break;
    case C_DUPLINE: duplicate_line(b); break;
    case C_LINEUP: move_lines(b, -1); break;
    case C_LINEDOWN: move_lines(b, 1); break;
    case C_COMMENT: toggle_comment(b); break;
    case C_FIND: cmd_find(); break;
    case C_NEXT:
    case C_PREV:
        if (f_find.n)
            find_again(c == C_PREV);
        else
            cmd_find();
        break;
    case C_REPLACE: cmd_replace(); break;
    case C_GOTO: cmd_goto(); break;
    case C_BRACKET: cmd_bracket(); break;
    case C_RELOAD: cmd_reload(); break;
    case C_TAIL: cmd_tail(); break;
    case C_RECORD: cmd_record(); break;
    case C_PLAY: cmd_play(1); break;
    case C_PLAYN: cmd_play_many(); break;
    case C_CHANGES: cmd_changes(); break;
    case C_NEXTCHG: case C_PREVCHG: next_change(c == C_PREVCHG); break;
    case C_MARKS: cfg.marks = !cfg.marks; config_save(); break;
    case C_SPLIT: split_window(); break;
    case C_OTHER:
        if (split)
            other_window();
        else
            split_window();
        break;
    case C_WRAP:
        cfg.wrap = !cfg.wrap;
        b->follow = true;
        b->want = -1;
        config_save();
        break;
    case C_NUMBERS: cfg.numbers = !cfg.numbers; config_save(); break;
    case C_SYNTAX: cfg.syntax = !cfg.syntax; config_save(); break;
    case C_NEXTFILE: set_cur((curbuf + 1) % nbuf); break;
    case C_THEME: cmd_theme(); break;
    case C_TAB: {
        static Field f;
        snprintf(p, sizeof p, "%d", cfg.tab);
        field_set(&f, p);
        Item it[] = {
            {I_FIELD, 3, 2, 34, "&Width of a tab (1-16): ", &f, NULL, 0},
            {I_BUTTON, 10, 4, 0, "&OK", NULL, NULL, 1},
            {I_BUTTON, 20, 4, 0, "&Cancel", NULL, NULL, -1},
        };
        if (run_form("Tab Width", 40, 6, it, LEN(it), 0, false) == 1 && atoi(f.s) > 0) {
            cfg.tab = clamp(atoi(f.s), 1, 16);
            config_save();
        }
        break;
    }
    case C_SPACES:
        b->spaces = !b->spaces;
        cfg.spaces = b->spaces;
        config_save();
        break;
    case C_INDENT: cfg.indent = !cfg.indent; config_save(); break;
    case C_CRLF:
        b->crlf = !b->crlf;
        b->meta_dirty = true;
        break;
    case C_HELP: cmd_help(); break;
    case C_ABOUT:
        ask("About", "dcedit " VERSION "\nA text editor in the style of MS-DOS Edit\nfor Linux terminals and SSH.", false, "&OK",
            NULL, NULL, NULL);
        break;
    default:
        if (c >= C_FILE && c < C_FILE + nbuf)
            set_cur(c - C_FILE);
        if (c >= C_RECENT && c < C_RECENT + nhist) {
            struct stat st;
            int i = c - C_RECENT;
            snprintf(p, sizeof p, "%s", hist[i].path);
            if (stat(p, &st) == 0) {
                open_path(p, 0);
            } else {
                say(true, "%.200s does not exist any more.", p);
                history_drop(i);
            }
        }
        break;
    }
}

/* ---- 14 menus --------------------------------------------------------- */

typedef struct {
    int         cmd; /* 0: separator */
    const char *label, *key, *hint;
} MItem;

static const MItem M_FILE[] = {
    {C_NEW, "&New", "Ctrl+N", "Start a new, empty file"},
    {C_OPEN, "&Open...", "Ctrl+O", "Open a file"},
    {C_SAVE, "&Save", "Ctrl+S", "Save the file"},
    {C_SAVEAS, "Save &As...", "", "Save the file with another name"},
    {C_RELOAD, "&Reload", "", "Read the file again from the disk"},
    {C_LAST, "Open Last Sess&ion", "", "Open the files and windows of the last time"},
    {C_CLOSE, "&Close", "Ctrl+W", "Close the file"},
};
static const MItem M_EDIT[] = {
    {C_UNDO, "&Undo", "Ctrl+Z", "Take back the last change"},
    {C_REDO, "&Redo", "Ctrl+Y", "Do the change again"},
    {0, NULL, NULL, NULL},
    {C_CUT, "Cu&t", "Ctrl+X", "Move the selected text to the clipboard"},
    {C_COPY, "&Copy", "Ctrl+C", "Copy the selected text to the clipboard"},
    {C_PASTE, "&Paste", "Ctrl+V", "Insert the text of the clipboard"},
    {C_DELETE, "&Delete", "Del", "Delete the selected text"},
    {0, NULL, NULL, NULL},
    {C_SELALL, "Select &All", "Ctrl+A", "Select the whole file"},
    {C_MARK, "&Mark Text", "F8", "Select with the arrow keys alone"},
    {C_COLUMN, "Column &Block", "Alt+B", "Select a block between two columns, or type on many lines"},
    {0, NULL, NULL, NULL},
    {C_DELLINE, "Delete &Line", "Ctrl+K", "Delete the line of the cursor"},
    {C_DUPLINE, "Duplicate L&ine", "Ctrl+D", "Copy the line of the cursor below it"},
    {C_LINEUP, "Mo&ve Line Up", "Alt+Up", "Move the line, or the selected lines, up"},
    {C_LINEDOWN, "Move Line Do&wn", "Alt+Down", "Move the line, or the selected lines, down"},
    {C_COMMENT, "C&omment Lines", "Ctrl+/", "Make the selected lines comments, or text again"},
    {C_TRIM, "Trim Lin&e Ends", "", "Remove spaces from the ends of the selected lines, or of all lines"},
};
static const MItem M_SEARCH[] = {
    {C_FIND, "&Find...", "Ctrl+F", "Find text"},
    {C_NEXT, "Find &Next", "F3", "Find the same text again"},
    {C_PREV, "Find &Previous", "Shift+F3", "Find the same text backwards"},
    {C_REPLACE, "&Replace...", "Ctrl+R", "Find text and replace it"},
    {0, NULL, NULL, NULL},
    {C_FILTER, "Filter L&ines...", "Alt+L", "Show only the lines that have the text"},
    {C_FOLDER, "Find in F&older...", "Alt+G", "Find text in all files of a folder"},
    {C_RESULTS, "Folder Res&ults...", "Alt+R", "Show the results of the folder again"},
    {0, NULL, NULL, NULL},
    {C_GOTO, "&Go to Line...", "Ctrl+G", "Move to a line by its number"},
    {C_BRACKET, "Matching &Bracket", "Ctrl+B", "Move to the partner of the bracket at the cursor"},
    {0, NULL, NULL, NULL},
    {C_SETMARK, "Boo&kmark", "Alt+M", "Set a bookmark on this line, or remove it"},
    {C_NEXTMARK, "N&ext Bookmark", "Alt+J", "Go to the next bookmark"},
    {C_PREVMARK, "Pre&vious Bookmark", "Alt+K", "Go to the previous bookmark"},
    {C_NOMARKS, "Re&move All Bookmarks", "", "Remove the bookmarks of this file"},
};
static const MItem M_TOOLS[] = {
    {C_CHANGES, "Show &Changes...", "Alt+C", "Compare the text with the file on the disk"},
    {C_NEXTCHG, "&Next Change", "Alt+N", "Go to the next place that has changed since the last save"},
    {C_PREVCHG, "Pre&vious Change", "Alt+P", "Go to the previous place that has changed"},
    {0, NULL, NULL, NULL},
    {C_RECORD, "&Record Macro", "F9", "Remember the keys you press until F9 again"},
    {C_PLAY, "&Play Macro", "F5", "Press the recorded keys again"},
    {C_PLAYN, "Play &Many Times...", "", "Repeat the macro, or play it to the end of the file"},
};
static const MItem M_OPTIONS[] = {
    {C_THEME, "&Theme...", "", "Choose the colors"},
    {0, NULL, NULL, NULL},
    {C_TAB, "Tab &Width...", "", "How wide a tab character is shown"},
    {C_SPACES, "Tab Inserts &Spaces", "", "The Tab key inserts spaces instead of a tab"},
    {C_INDENT, "&Auto Indent", "", "A new line starts below the text of the previous one"},
    {C_CRLF, "D&OS Line Endings", "", "Save this file with CR LF line endings"},
    {C_SESSION, "&Reopen Last Session", "", "Without a file name, dcedit opens the files of the last time"},
};
static const MItem M_HELP[] = {
    {C_HELP, "&Keys", "F1", "The keys of the editor"},
    {C_PALETTE, "&Find a Command...", "Ctrl+P", "Type a part of the name of a command or a file"},
    {C_ABOUT, "&About", "", "About dcedit"},
};

/* "&1 name" for a menu; & in a name would mark a hot letter */
static void menu_name(char *o, size_t cap, int no, const char *path, const char *mark)
{
    const char *s = base_name(path);
    int w = 0, k = 0, l = (int)strlen(s);
    while (k < l && w < 24 && k < 70) { /* whole characters only */
        uint32_t c;
        k += dec(s + k, l - k, &c);
        w += cwidth(c);
    }
    int at = snprintf(o, cap, "%s%d ", no < 10 ? "&" : "", no);
    snprintf(o + at, cap - (size_t)at, "%.*s%s", k, s, mark);
    for (char *q = o + at; *q; q++)
        *q = *q == '&' ? '+' : *q;
}

static int menu_items(int m, const MItem **res)
{
    static MItem view[13 + MAXBUF], file[21];
    static char  recent[9][100];
    static char  name[MAXBUF][100], key[MAXBUF][8];
    switch (m) {
    case 1: *res = M_EDIT; return LEN(M_EDIT);
    case 2: *res = M_SEARCH; return LEN(M_SEARCH);
    case 4: *res = M_TOOLS; return LEN(M_TOOLS);
    case 5: *res = M_OPTIONS; return LEN(M_OPTIONS);
    case 6: *res = M_HELP; return LEN(M_HELP);
    default: break;
    }
    int n = 0;
    if (m == 0) {
        int k = 0;
        for (; n < LEN(M_FILE); n++)
            file[n] = M_FILE[n];
        file[n++] = (MItem){0, NULL, NULL, NULL};
        for (int i = 0; i < nhist && k < imin(LEN(recent), imax(H - 15, 3)); i++) {
            bool open = false;
            for (int j = 0; j < nbuf; j++)
                open = open || (bufs[j]->abs && !strcmp(bufs[j]->abs, hist[i].path));
            if (open)
                continue;
            menu_name(recent[k], sizeof recent[k], k + 1, hist[i].path, "");
            file[n++] = (MItem){C_RECENT + i, recent[k++], "", hist[i].path};
        }
        if (k)
            file[n++] = (MItem){0, NULL, NULL, NULL};
        file[n++] = (MItem){C_EXIT, "E&xit", "Ctrl+Q", "Leave the editor"};
        *res = file;
        return n;
    }
    view[n++] = (MItem){C_NUMBERS, "&Line Numbers", "", "Show the number of each line"};
    view[n++] = (MItem){C_SYNTAX, "&Syntax Colors", "", "Color the code by its type"};
    view[n++] = (MItem){C_WRAP, "&Word Wrap", "Alt+Z", "Continue long lines on the next row"};
    view[n++] = (MItem){C_BLANKS, "&Invisible Characters", "Alt+I", "Show tabs, and spaces at the ends of lines"};
    view[n++] = (MItem){C_MARKS, "&Change Marks", "", "Show at the left edge what has changed since the last save"};
    view[n++] = (MItem){0, NULL, NULL, NULL};
    view[n++] = (MItem){C_SPLIT, "S&plit Window", "F4", "Show two windows, or one again"};
    view[n++] = (MItem){C_OTHER, "&Other Window", "F7", "Go to the other window"};
    view[n++] = (MItem){C_TAIL, "&Follow File", "", "Show new lines as the file grows, like tail -f"};
    view[n++] = (MItem){0, NULL, NULL, NULL};
    view[n++] = (MItem){C_NEXTFILE, "&Next File", "F6", "Go to the next open file"};
    for (int i = 0; i < nbuf; i++) {
        menu_name(name[i], sizeof name[i], i + 1, title_of(bufs[i]), is_dirty(bufs[i]) ? " *" : "");
        snprintf(key[i], sizeof key[i], i < 9 ? "Alt+%d" : "", i + 1);
        view[n++] = (MItem){C_FILE + i, name[i], key[i], "Go to this file"};
    }
    *res = view;
    return n;
}

static bool cmd_checked(int c)
{
    const Buf *b = cur();
    switch (c) {
    case C_NUMBERS: return cfg.numbers;
    case C_WRAP: return cfg.wrap;
    case C_SPLIT: return split;
    case C_MARKS: return cfg.marks;
    case C_RECORD: return recording;
    case C_TAIL: return b->tail;
    case C_SYNTAX: return cfg.syntax;
    case C_SPACES: return b->spaces;
    case C_INDENT: return cfg.indent;
    case C_CRLF: return b->crlf;
    case C_MARK: return b->mark && !b->col;
    case C_COLUMN: return col_on(b);
    case C_BLANKS: return cfg.blanks;
    case C_SESSION: return cfg.session;
    case C_SETMARK: return mark_at(b, b->c.y);
    default: return c == C_FILE + curbuf;
    }
}

/* Shows the menu and returns the chosen command. */
static int run_menu(int m, bool open)
{
    const int M = LEN(MENU_TITLE);
    int sel = 0;
    bool held = false; /* the mouse button that opened the menu is still down */
    Ev e;
    for (;;) {
        const MItem *it;
        int n = menu_items(m, &it), w = 0, kw = 0;
        for (int i = 0; i < n; i++)
            if (it[i].cmd) {
                w = imax(w, str_width(it[i].label));
                kw = imax(kw, (int)strlen(it[i].key));
            }
        w += kw + 6;
        int x = imax(imin(menu_x(m), W - w - 2), 0), h = imin(n, H - 4);
        int off = clamp(sel - h + 1, 0, n); /* long list of files in a low window */
        if (!input_pending()) {
            draw_all(m, open && sel >= 0 ? it[sel].hint : "Press a letter, or use the arrow keys and Enter. Esc closes.");
            if (open) {
                draw_box(x, 1, w, h + 2, A_MENU, NULL);
                for (int r = 0; r < h; r++) {
                    int i = r + off;
                    if (!it[i].cmd) {
                        fill(x, 2 + r, w, 1, glyph(0x2500, '-'), A_MENU);
                        put(x, 2 + r, glyph(0x251c, '+'), A_MENU);
                        put(x + w - 1, 2 + r, glyph(0x2524, '+'), A_MENU);
                        continue;
                    }
                    bool en = cmd_enabled(it[i].cmd), on = i == sel;
                    int at = on ? A_MSEL : en ? A_MENU : A_MOFF;
                    fill(x + 1, 2 + r, w - 2, 1, ' ', at);
                    if (cmd_checked(it[i].cmd))
                        put(x + 1, 2 + r, glyph(0x2022, '*'), at);
                    put_hot(x + 3, 2 + r, it[i].label, at, !en ? at : on ? A_MSELHOT : A_MHOT);
                    put_str(x + w - 2 - (int)strlen(it[i].key), 2 + r, it[i].key, at, kw);
                }
            }
            curx = -1;
            screen_flush();
        }
        get_event(&e);
        int pick = -1;
        if (e.key == K_MOUSE) {
            if (e.m > M_UP)
                continue;
            if (e.my == 0 && e.m != M_UP) {
                int k = -1;
                for (int i = 0; i < M; i++)
                    if (e.mx >= menu_x(i) && e.mx < menu_x(i + 1))
                        k = i;
                if (e.m == M_DOWN && (k < 0 || (k == m && open)))
                    return C_NONE;
                if (k >= 0 && (k != m || !open)) {
                    m = k;
                    sel = 0;
                    open = true;
                }
                held = held || e.m == M_DRAG;
                continue;
            }
            int r = e.my - 2 + off;
            bool in = open && e.mx > x && e.mx < x + w - 1 && e.my >= 2 && e.my < 2 + h;
            if (in && it[r].cmd)
                sel = r;
            if (in && e.m == M_DRAG)
                held = true;
            if (e.m == M_DOWN && !in)
                return C_NONE;
            if (in && it[r].cmd && (e.m == M_DOWN || (e.m == M_UP && held)))
                pick = r;
        } else if (e.key == K_ESC || e.key == K_F10 || e.key == CT('c')) {
            return C_NONE;
        } else if (e.key == K_LEFT || e.key == K_RIGHT || e.key == 9 || e.key == K_BTAB) {
            m = (m + (e.key == K_LEFT || e.key == K_BTAB ? M - 1 : 1)) % M;
            sel = 0;
        } else if (e.key == K_UP || e.key == K_DOWN) {
            if (!open)
                open = true;
            else
                do
                    sel = (sel + (e.key == K_UP ? n - 1 : 1)) % n;
                while (!it[sel].cmd);
        } else if (e.key == K_HOME) {
            sel = 0;
        } else if (e.key == K_END) {
            sel = n - 1;
        } else if (e.key == K_ENTER) {
            if (open)
                pick = sel;
            open = true;
        } else if (e.key >= 32 && e.key < 127) {
            int c = tolower(e.key);
            if (open && !(e.mod & ALT))
                for (int i = 0; i < n; i++)
                    if (it[i].cmd && hot_letter(it[i].label) == c)
                        pick = sel = i;
            if (!open || (e.mod & ALT))
                for (int i = 0; i < M; i++)
                    if (hot_letter(MENU_TITLE[i]) == c) {
                        m = i;
                        sel = 0;
                        open = true;
                    }
        } else if (e.key < 32) { /* a shortcut such as Ctrl+S works here too */
            unread_key();
            return C_NONE;
        }
        if (pick >= 0 && cmd_enabled(it[pick].cmd))
            return it[pick].cmd;
    }
}

/* Find a Command: all commands and files in one list that gets shorter as the
 * text is typed. */
typedef struct {
    int         cmd, score, no;
    char        text[200]; /* what is shown and searched */
    const char *key, *hint;
} PItem;

static int pitem_cmp(const void *pa, const void *pb)
{
    const PItem *a = pa, *b = pb;
    return a->score != b->score ? b->score - a->score : a->no - b->no;
}

/* 0: some word of the query is missing */
static int palette_score(const PItem *p, const char *query)
{
    char q[256], t[200], h[200], *save = NULL;
    int n = (int)strnlen(p->text, sizeof t - 1), k = (int)strnlen(p->hint, sizeof h - 1), score = 1;
    snprintf(q, sizeof q, "%.250s", query);
    fold(q, q, (int)strlen(q));
    fold(t, p->text, n);
    fold(h, p->hint, k);
    t[n] = h[k] = 0;
    for (char *w = strtok_r(q, " ", &save); w; w = strtok_r(NULL, " ", &save)) {
        const char *s = strstr(t, w);
        int best = strstr(h, w) ? 1 : 0;
        for (; s; s = strstr(s + 1, w))
            best = imax(best, s == t || !is_word(s[-1]) ? 4 : 2);
        if (!best)
            return 0;
        score += best;
    }
    return score;
}

static void cmd_palette(void)
{
    Field f = {0};
    int n = 0, count = 0, sel = 0, top = 0, cap = 0;
    PItem *a = NULL;
    Ev e;
    for (bool fresh = true;;) {
        if (fresh) {
            n = 0;
            long line = strspn(f.s, "0123456789") == (size_t)f.n && f.n ? strtol(f.s, NULL, 10) : 0;
            for (int m = 0; m <= LEN(MENU_TITLE); m++) { /* the last round: open and recent files */
                const MItem *it = NULL;
                int k = m < LEN(MENU_TITLE) ? menu_items(m, &it) : nbuf + nhist;
                for (int i = 0; i < k; i++) {
                    if (n == cap)
                        a = xrealloc(a, (size_t)(cap = cap * 2 + 128) * sizeof *a);
                    PItem *p = &a[n];
                    *p = (PItem){.no = n, .key = "", .hint = ""};
                    if (it) {
                        if (!it[i].cmd || it[i].cmd == C_PALETTE || (it[i].cmd >= C_FILE && it[i].cmd < C_THEME))
                            continue;
                        p->cmd = it[i].cmd;
                        p->key = it[i].key;
                        p->hint = it[i].hint;
                        size_t o = 0;
                        for (const char *s = it[i].label; *s && o + 1 < sizeof p->text; s++)
                            if (*s != '&')
                                p->text[o++] = *s;
                        snprintf(p->text + o, sizeof p->text - o, "  (%s)", MENU_TITLE[m] + 1);
                    } else if (i < nbuf) {
                        p->cmd = C_FILE + i;
                        p->key = "open file";
                        snprintf(p->text, sizeof p->text, "%.190s", title_of(bufs[i]));
                    } else {
                        bool open = false;
                        for (int j = 0; j < nbuf; j++)
                            open = open || (bufs[j]->abs && !strcmp(bufs[j]->abs, hist[i - nbuf].path));
                        if (open || strlen(hist[i - nbuf].path) >= sizeof p->text)
                            continue;
                        p->cmd = C_RECENT + i - nbuf;
                        p->key = "recent file";
                        snprintf(p->text, sizeof p->text, "%s", hist[i - nbuf].path);
                    }
                    p->score = palette_score(p, f.s);
                    n += p->score > 0;
                }
            }
            if (line > 0) {
                if (n == cap)
                    a = xrealloc(a, (size_t)(cap = cap * 2 + 128) * sizeof *a);
                a[n] = (PItem){.cmd = C_NONE, .score = INT_MAX, .key = "", .hint = ""};
                snprintf(a[n++].text, sizeof a->text, "Go to line %ld", line);
            }
            count = n;
            if (n)
                qsort(a, (size_t)n, sizeof *a, pitem_cmp);
            sel = top = 0;
            fresh = false;
        }
        int w = imin(imax(W - 8, 20), 72), h = clamp(H - 6, 5, 20), x = imax((W - w) / 2, 0), y = 2, rows = imax(h - 4, 1);
        top = clamp(clamp(top, sel - rows + 1, sel), 0, count - rows);
        if (!input_pending()) {
            draw_all(-1, count && a[sel].hint[0] ? a[sel].hint : "Type a part of the name of a command or a file");
            curx = -1;
            draw_box(x, y, w, h, A_DLG, "Find a Command");
            field_draw(&f, x + 2, y + 1, w - 4, true);
            for (int i = 0; i < rows && top + i < count; i++) {
                const PItem *p = &a[top + i];
                bool on = top + i == sel, en = !p->cmd || cmd_enabled(p->cmd);
                int at = on ? A_LSEL : en ? A_LIST : A_MOFF, kw = (int)strlen(p->key);
                fill(x + 1, y + 3 + i, w - 2, 1, ' ', at);
                if (p->cmd && cmd_checked(p->cmd))
                    put(x + 1, y + 3 + i, glyph(0x2022, '*'), at);
                put_path(x + 3, y + 3 + i, p->text, at, w - 7 - kw);
                put_str(x + w - 2 - kw, y + 3 + i, p->key, at, kw);
            }
            if (!count)
                put_str(x + 3, y + 3, "(nothing has this name)", A_MOFF, w - 5);
            if (count > rows)
                put(x + w - 1, y + 3 + thumb_pos(rows, sel, count - 1), glyph(0x2588, '#'), A_DLG);
            screen_flush();
        }
        get_event(&e);
        bool go = false;
        if (e.key == K_ESC || e.key == CT('c') || e.key == CT('q') || e.key == CT('p'))
            break;
        if (e.key == K_MOUSE && e.m == M_DOWN && (e.mx < x || e.mx >= x + w || e.my < y || e.my >= y + h))
            break;
        if (list_key(&e, y + 3, rows, count, &sel, &top, &go)) {
            go = go || (e.key == K_MOUSE && e.m == M_DOWN);
        } else if (e.key != K_MOUSE) {
            char old[sizeof f.s];
            memcpy(old, f.s, (size_t)f.n + 1);
            field_key(&f, &e);
            fresh = strcmp(old, f.s) != 0;
        }
        if (!go)
            continue;
        PItem p = a[sel];
        free(a);
        if (!p.cmd) {
            Buf *b = cur();
            long v = strtol(f.s, NULL, 10);
            set_pos(b, v > b->n ? b->n - 1 : (int)v - 1, 0);
            clear_sel(b);
            moved_cursor(b);
        } else if (cmd_enabled(p.cmd)) {
            run_cmd(p.cmd);
        } else {
            say(false, "%.100s cannot be used now.", p.text);
        }
        return;
    }
    free(a);
}

/* A list of the themes at the right. The chosen one shows at once. */
static void theme_show(int i)
{
    cfg.theme = i;
    colors_init();
    front_invalidate();
}

static void cmd_theme(void)
{
    int was = cfg.theme, n = theme_count(), sel = was, top = 0;
    Ev e;
    for (;;) {
        int w = imin(30, W), rows = clamp(H - 6, 1, n), x = imax(W - w - 3, 0), y = 2;
        top = clamp(clamp(top, sel - rows + 1, sel), 0, n - rows);
        if (!input_pending()) {
            draw_all(-1, "Arrows: choose  Enter: keep  Esc: bring the old one back");
            curx = -1;
            draw_box(x, y, w, rows + 2, A_DLG, "Theme");
            for (int i = 0; i < rows; i++) {
                int at = top + i == sel ? A_LSEL : A_LIST;
                fill(x + 1, y + 1 + i, w - 2, 1, ' ', at);
                put_str(x + 3, y + 1 + i, theme_name(top + i), at, w - 5);
            }
            if (n > rows)
                put(x + w - 1, y + 1 + thumb_pos(rows, sel, n - 1), glyph(0x2588, '#'), A_DLG);
            screen_flush();
        }
        get_event(&e);
        bool go = false;
        if (e.key == K_ESC || e.key == CT('c') || e.key == CT('q') || e.key == 'q' ||
            (e.key == K_MOUSE && e.m == M_DOWN && (e.mx < x || e.mx >= x + w || e.my < y || e.my >= y + rows + 2))) {
            theme_show(was);
            return;
        }
        if (e.key == 't' || e.key == 'j')
            sel = (sel + 1) % n;
        else if (e.key == 'T' || e.key == 'k')
            sel = (sel + n - 1) % n;
        else
            list_key(&e, y + 1, rows, n, &sel, &top, &go);
        if (sel != cfg.theme)
            theme_show(sel);
        if (go)
            break;
    }
    char p[PATH_MAX], how[100], v[64];
    bool bad = !config_path(p, sizeof p, false) || dk_save_theme(p, theme_name(sel), how, sizeof how);
    if (!bad && dk_get(p, "theme", v, sizeof v)) /* else it went to the shared settings */
        snprintf(cfg.own_theme, sizeof cfg.own_theme, "%s", v);
    if (bad)
        say(true, "The theme could not be saved.");
    else
        say(false, "Theme %s, %s.", theme_name(sel), how);
}

/* ---- 15 main ---------------------------------------------------------- */

static void mouse_event(Buf *b, const Ev *e)
{
    enum { D_NONE, D_TEXT, D_BAR, D_SPLIT };
    static int drag;
    /* is the mouse over the window that is not active? */
    bool in_other = split_on() && e->my >= 1 && e->my < H - 1 && (e->my >= 2 + upper_rows()) != active;
    if (e->m == M_WHEELUP || e->m == M_WHEELDOWN) {
        if (in_other)
            other_window();
        scroll_rows(cur(), e->m == M_WHEELUP ? -3 : 3);
        cur()->follow = false;
        if (in_other)
            other_window();
        return;
    }
    if (e->m == M_DOWN && split_on() && e->my == 2 + upper_rows()) {
        drag = D_SPLIT; /* the border between the windows */
        return;
    }
    if (e->m == M_DOWN && in_other) {
        other_window();
        b = cur();
    }
    int h = text_h(), y0 = text_y();
    if (e->m == M_UP) {
        drag = D_NONE;
        if (col_on(b) && b->an.y == b->c.y && b->ca == b->cc) /* a click without moving */
            clear_sel(b);
        return;
    }
    if (e->m == M_DOWN) {
        drag = D_NONE;
        if (e->my == 0) {
            for (int i = 0; i < LEN(MENU_TITLE); i++)
                if (e->mx >= menu_x(i) && e->mx < menu_x(i + 1)) {
                    int c = run_menu(i, true);
                    if (c)
                        run_cmd(c);
                    return;
                }
            return;
        }
        if (e->my == H - 2 && (e->mx == 1 || e->mx == W - 2)) {
            b->left = imax(b->left + (e->mx == 1 ? -8 : 8), 0);
            b->follow = false;
            return;
        }
        if (e->mx == W - 1 && e->my >= y0 && e->my < y0 + h) {
            if (e->my == y0 || e->my == y0 + h - 1) {
                scroll_rows(b, e->my == y0 ? -1 : 1);
                b->follow = false;
                return;
            }
            drag = D_BAR;
        } else if (e->my >= y0 && e->my < y0 + h && e->mx < W - 1) {
            drag = D_TEXT;
        }
    }
    if (drag == D_BAR && h > 3) {
        int r = clamp(e->my - y0 - 1, 0, h - 3);
        b->top = (int)((int64_t)r * imax(cfg.wrap ? b->n - 1 : b->n - h, 0) / (h - 3));
        b->topx = 0;
        b->follow = false;
    } else if (drag == D_SPLIT && split_on()) {
        split_rows = clamp(e->my - 2, 2, H - 7);
    } else if (drag == D_TEXT) {
        Pos p = screen_pos(b, e->mx, e->my);
        int y = p.y, col = clamp(e->mx - text_x(b) + b->left, 0, COL_MAX);
        if (e->m == M_DOWN ? (e->mod & ALT) && !cfg.wrap : col_on(b)) { /* Alt: a block */
            bool start = e->m == M_DOWN;
            b->mark = false;
            col_place(b, start ? y : b->an.y, start ? col : b->ca, y, col);
            b->joinkind = JOIN_NONE;
            return;
        }
        bool more = e->m == M_DRAG || (e->mod & SHIFT);
        if (more && !b->sel)
            b->an = b->c;
        if (!more) {
            clear_sel(b);
            b->an = p;
        }
        b->sel = true;
        b->col = false;
        b->c = p;
        moved_cursor(b);
        const Line *l = ln(b, y);
        if (e->m == M_DOWN && e->clicks == 2) { /* word */
            int s = p.x, t = p.x;
            while (s > 0 && is_word(l->s[s - 1]))
                s--;
            while (t < (int)l->len && is_word(l->s[t]))
                t++;
            b->an.x = s;
            b->c.x = t;
        } else if (e->m == M_DOWN && e->clicks == 3) { /* line */
            b->an.x = 0;
            b->c = y < b->n - 1 ? (Pos){y + 1, 0} : (Pos){y, (int)l->len};
        }
    }
}

static bool move_key(Buf *b, const Ev *e)
{
    bool ctrl = e->mod & CTRL, extend = (e->mod & SHIFT) || b->mark;
    if (e->key < K_UP || e->key > K_PGDN)
        return false;
    if (col_on(b) ? extend : (e->mod & SHIFT) && (e->mod & ALT)) {
        if (col_on(b) || col_start(b))
            col_move(b, e);
        return true;
    }
    if (col_on(b))
        clear_sel(b);
    Pos old = b->c;
    if (has_sel(b) && !extend && !ctrl && (e->key == K_LEFT || e->key == K_RIGHT)) {
        Pos s, t;
        sel_range(b, &s, &t);
        b->c = e->key == K_LEFT ? s : t;
        clear_sel(b);
        moved_cursor(b);
        return true;
    }
    int page = imax(text_h() - 1, 1);
    const Line *l = ln(b, b->c.y);
    bool vertical = false;
    switch (e->key) {
    case K_UP: move_rows(b, -1); vertical = true; break;
    case K_DOWN: move_rows(b, 1); vertical = true; break;
    case K_PGUP: scroll_rows(b, -page); move_rows(b, -page); vertical = true; break;
    case K_PGDN: scroll_rows(b, page); move_rows(b, page); vertical = true; break;
    case K_LEFT: b->c = ctrl ? word_left(b, b->c) : step_left(b, b->c); break;
    case K_RIGHT: b->c = ctrl ? word_right(b, b->c) : step_right(b, b->c); break;
    case K_HOME:
        if (ctrl) {
            set_pos(b, 0, 0);
        } else if (cursor_row(b).x > 0 && b->c.x != cursor_row(b).x) { /* wrapped: the start of the row */
            b->c.x = cursor_row(b).x;
        } else { /* first the start of the text, then the start of the line */
            int k = 0;
            while (k < (int)l->len && (l->s[k] == ' ' || l->s[k] == '\t'))
                k++;
            b->c.x = b->c.x == k ? 0 : k;
        }
        break;
    case K_END: {
        int end = ctrl ? -1 : row_end(b, l, cursor_row(b).x);
        end = end < 0 ? INT_MAX : prev_char(l->s, end);
        if (!ctrl && end == b->c.x) /* at the end of a wrapped row: to the end of the line */
            end = INT_MAX;
        set_pos(b, ctrl ? b->n - 1 : b->c.y, end);
        break;
    }
    default: break;
    }
    if (macro_many && e->key != K_HOME && e->key != K_END &&
        (!pos_cmp(old, b->c) || (e->key == K_DOWN && b->c.y > old.y && b->c.y == b->n - 1 && !ln(b, b->c.y)->len)))
        macro_fail = true; /* the start or the end of the file */
    if (extend && !b->sel) {
        b->an = old;
        b->sel = true;
        b->col = false;
    } else if (!extend) {
        b->sel = false;
    }
    int want = b->want;
    moved_cursor(b);
    if (vertical)
        b->want = want;
    return true;
}

static void handle(const Ev *e)
{
    Buf *b = cur();
    int k = e->key, c = C_NONE;
    if (k == K_RESIZE || k == K_TICK)
        return;
    if (k != K_MOUSE || e->m != M_UP) /* the click that gave the message ends with M_UP */
        message[0] = 0;
    if (k == K_MOUSE) {
        mouse_event(b, e);
        return;
    }
    if (k == K_PASTE) {
        insert_paste(b, &paste);
        return;
    }
    if (e->mod == ALT && (k == K_UP || k == K_DOWN)) {
        run_cmd(k == K_UP ? C_LINEUP : C_LINEDOWN);
        return;
    }
    if (move_key(b, e))
        return;
    if (e->mod & ALT) {
        if (k == K_BS) {
            delete_key(b, true, true);
            return;
        }
        if (k >= '1' && k <= '9' && k - '1' < nbuf) {
            set_cur(k - '1');
            return;
        }
        if (k == 'x')
            c = C_EXIT;
        if (k == 'z')
            c = C_WRAP;
        if (k == '/')
            c = C_COMMENT;
        if (k == 'c')
            c = C_CHANGES;
        if (k == 'n')
            c = C_NEXTCHG;
        if (k == 'p')
            c = C_PREVCHG;
        static const char KEY[] = "bgijklmr";
        static const uint8_t CMD[] = {C_COLUMN, C_FOLDER, C_BLANKS, C_NEXTMARK, C_PREVMARK, C_FILTER, C_SETMARK, C_RESULTS};
        if (k > 0 && k < 128 && strchr(KEY, k))
            c = CMD[strchr(KEY, k) - KEY];
        for (int i = 0; i < LEN(MENU_TITLE) && !c; i++)
            if (hot_letter(MENU_TITLE[i]) == k)
                c = run_menu(i, true);
        if (c)
            run_cmd(c);
        return;
    }
    switch (k) {
    case K_ESC:
        show_matches = false;
        if (b->mark || col_on(b)) {
            clear_sel(b);
            return;
        }
        c = run_menu(0, false);
        break;
    case K_F10: c = run_menu(0, false); break;
    case K_ENTER:
        if (col_on(b)) {
            clear_sel(b);
            return;
        }
        new_line(b, cfg.indent && (playing || !input_pending())); /* not when text is streaming in */
        return;
    case K_BS: delete_key(b, true, false); return;
    case K_DEL:
        if ((e->mod & SHIFT) && cmd_enabled(C_CUT))
            c = C_CUT;
        else {
            delete_key(b, false, e->mod & CTRL);
            return;
        }
        break;
    case K_INS:
        if (e->mod & SHIFT)
            c = C_PASTE;
        else if (e->mod & CTRL)
            c = C_COPY;
        else
            overwrite = !overwrite;
        break;
    case 9: indent_key(b, false); return;
    case K_BTAB: indent_key(b, true); return;
    case 0: case K_F8: c = C_MARK; break;
    case K_F1: c = C_HELP; break;
    case K_F2: case CT('s'): c = C_SAVE; break;
    case K_F3: c = e->mod & SHIFT ? C_PREV : C_NEXT; break;
    case K_F13: c = C_PREV; break; /* PuTTY: Shift+F3 */
    case K_F4: c = C_SPLIT; break;
    case K_F5: c = C_PLAY; break;
    case K_F6: c = C_NEXTFILE; break;
    case K_F7: c = C_OTHER; break;
    case K_F9: c = C_RECORD; break;
    case CT('p'): c = C_PALETTE; break;
    case CT('b'): c = C_BRACKET; break;
    case CT('n'): c = C_NEW; break;
    case CT('o'): c = C_OPEN; break;
    case CT('w'): c = C_CLOSE; break;
    case CT('q'): c = C_EXIT; break;
    case CT('z'): c = C_UNDO; break;
    case CT('y'): c = C_REDO; break;
    case CT('x'): c = C_CUT; break;
    case CT('c'): c = C_COPY; break;
    case CT('v'): c = C_PASTE; break;
    case CT('a'): c = C_SELALL; break;
    case CT('k'): c = C_DELLINE; break;
    case CT('d'): c = C_DUPLINE; break;
    case 31: c = C_COMMENT; break; /* Ctrl+/ */
    case CT('f'): c = C_FIND; break;
    case CT('r'): c = C_REPLACE; break;
    case CT('g'): case CT('l'): c = C_GOTO; break;
    default:
        if (k >= 32 && k < K_NONE) {
            char u[4];
            int n = enc((uint32_t)k, u);
            const Line *l = ln(b, b->c.y);
            if (col_on(b)) {
                col_insert(b, u, (size_t)n, false);
                return;
            }
            if (overwrite && !has_sel(b) && b->c.x < (int)l->len) {
                group_begin(b);
                ed_delete(b, b->c, step_right(b, b->c), JOIN_NONE);
                insert_text(b, u, (size_t)n, JOIN_NONE);
                group_end(b);
            } else {
                insert_text(b, u, (size_t)n, JOIN_TYPE);
            }
        }
        return;
    }
    if (c)
        run_cmd(c);
}

static void on_signal(int s)
{
    if (s == SIGWINCH)
        got_winch = 1;
    else
        got_hup = 1;
}

static void on_crash(int s)
{
    term_restore();
    signal(s, SIG_DFL);
    raise(s);
}

static void signals_init(void)
{
    static const int wait[] = {SIGWINCH, SIGHUP, SIGTERM, SIGINT, SIGQUIT};
    struct sigaction sa = {.sa_handler = on_signal};
    sigset_t block;
    sigemptyset(&block);
    sigemptyset(&sa.sa_mask);
    for (int i = 0; i < LEN(wait); i++) {
        sigaction(wait[i], &sa, NULL);
        sigaddset(&block, wait[i]);
    }
    sigprocmask(SIG_BLOCK, &block, &wait_mask); /* delivered only inside ppoll */
    for (int i = 0; i < LEN(wait); i++)
        sigdelset(&wait_mask, wait[i]);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
#ifndef __SANITIZE_ADDRESS__
    static const int crash[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT};
    for (int i = 0; i < LEN(crash); i++)
        signal(crash[i], on_crash);
#else
    (void)on_crash;
#endif
}

static void term_detect(void)
{
    const char *t = getenv("TERM"), *ct = getenv("COLORTERM"), *nc = getenv("NO_COLOR");
    t = t ? t : "";
    term_linux = !strcmp(t, "linux");
    in_tmux = getenv("TMUX") != NULL;
    in_screen = !in_tmux && !strncmp(t, "screen", 6);
    if (nc && *nc)
        color_mode = CM_NONE;
    else if (ct && (!strcmp(ct, "truecolor") || !strcmp(ct, "24bit")))
        color_mode = CM_TRUE;
    else if (strstr(t, "256") || strstr(t, "direct") || !strncmp(t, "xterm", 5))
        color_mode = CM_256;
    else if (!strncmp(t, "vt1", 3) || !strncmp(t, "vt2", 3))
        color_mode = CM_NONE;
    else
        color_mode = CM_16;
    /* Servers often have no locale at all although the terminal is UTF-8, so
     * ASCII is used only if another character set is named. */
    const char *v[] = {getenv("LC_ALL"), getenv("LC_CTYPE"), getenv("LANG")};
    for (int i = 0; i < 3; i++)
        if (v[i] && *v[i]) {
            const char *dot = strchr(v[i], '.');
            ascii_only = dot && strncasecmp(dot + 1, "utf", 3);
            break;
        }
}

static const char USAGE[] =
    "Usage: dcedit [OPTIONS] [+LINE] [FILE]...\n"
    "       command | dcedit -\n"
    "\n"
    "A text editor in the style of MS-DOS Edit.  Esc opens the menus, F1 shows\n"
    "the keys.\n"
    "\n"
    "  +LINE               put the cursor on this line of the next file\n"
    "  -                   read the text from standard input\n"
    "  -f, --follow        show new lines as the files grow, like tail -f\n"
    "  -l, --last          open the files and windows of the last time\n"
    "  -t, --theme NAME    colors, for this time; see below\n"
    "      --color MODE    auto, true, 256, 16 or none\n"
    "      --ascii         do not use line drawing characters\n"
    "      --unicode       use them whatever the locale is\n"
    "      --no-mouse      leave the mouse to the terminal\n"
    "  -h, --help          this help\n"
    "  -V, --version       version\n"
    "\n"
    "Settings are kept in ~/.config/dcedit/config, backups of unsaved text in\n"
    "~/.local/state/dcedit.\n"
    "\n"
    "Themes, also in the Options menu:\n";

static void usage(void)
{
    int col = 0, n = theme_count();
    fputs(USAGE, stdout);
    for (int i = 0; i < n; i++) {
        const char *s = theme_name(i);
        int k = (int)strlen(s) + 2;
        if (col + k > 76)
            col = 0;
        printf("%s%s%s", col ? " " : i ? "\n  " : "  ", s, i + 1 < n ? "," : "\n");
        col += k;
    }
}

/* dcedit --write-file PATH: saves standard input; started through sudo */
static int write_file(const char *path)
{
    char *s;
    size_t n;
    Buf *b = buf_new();
    bool ok = read_all(0, 0, &s, &n) && buf_fill(b, s, n, false) && buf_save(b, path);
    if (!ok)
        fprintf(stderr, "dcedit: cannot write %s: %s\n", path, strerror(errno));
    buf_free(b);
    return ok ? 0 : 1;
}

static void fail(const char *f, const char *a)
{
    fputs("dcedit: ", stderr);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
    fprintf(stderr, f, a);
#pragma GCC diagnostic pop
    fputc('\n', stderr);
    exit(2);
}

int main(int argc, char **argv)
{
    static const char *const MODES[] = {"none", "16", "256", "true"};
    const char *start_dir = NULL;
    char problem[300] = "";
    int line = 0;
    bool opts = true, follow = false, last = false;
    if (argc == 3 && !strcmp(argv[1], "--write-file"))
        return write_file(argv[2]);
    term_detect();
    config_load();
    int detected = color_mode;
    if (color_mode != CM_NONE && shared.color >= 0) /* NO_COLOR goes before the settings */
        color_mode = shared.color == 24 ? CM_TRUE : shared.color == 8 ? CM_256 : shared.color ? CM_16 : CM_NONE;
    use_mouse = shared.mouse != 0;
    ascii_only = ascii_only || shared.ascii > 0;
    history_load();
    for (int pass = 0; pass < 2; pass++) { /* options first, then files */
        opts = true;
        for (int i = 1; i < argc; i++) {
            const char *a = argv[i];
            if (opts && a[0] == '-' && a[1]) {
                bool theme = !strcmp(a, "-t") || !strcmp(a, "--theme"), color = !strcmp(a, "--color");
                if ((theme || color) && i + 1 >= argc)
                    fail("%s needs a value", a);
                if (!strcmp(a, "--")) {
                    opts = false;
                } else if (theme) {
                    cfg.theme = theme_find(argv[++i]);
                    if (cfg.theme < 0)
                        fail("unknown theme '%s' (see dcedit --help)", argv[i]);
                } else if (color) {
                    const char *v = argv[++i];
                    int m = -1;
                    for (int k = 0; k < LEN(MODES); k++)
                        if (!strcmp(v, MODES[k]))
                            m = k;
                    if (m >= 0)
                        color_mode = m;
                    else if (!strcmp(v, "auto"))
                        color_mode = detected;
                    else
                        fail("unknown color mode '%s' (auto, true, 256, 16, none)", v);
                } else if (!strcmp(a, "-f") || !strcmp(a, "--follow")) {
                    follow = true;
                } else if (!strcmp(a, "-l") || !strcmp(a, "--last")) {
                    last = true;
                } else if (!strcmp(a, "--ascii")) {
                    ascii_only = true;
                } else if (!strcmp(a, "--unicode")) {
                    ascii_only = false;
                } else if (!strcmp(a, "--no-mouse")) {
                    use_mouse = false;
                } else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
                    usage();
                    return 0;
                } else if (!strcmp(a, "-V") || !strcmp(a, "--version")) {
                    puts("dcedit " VERSION);
                    return 0;
                } else {
                    fail("unknown option '%s' (see dcedit --help)", a);
                }
                continue;
            }
            if (!pass)
                continue;
            if (opts && a[0] == '+' && isdigit((unsigned char)a[1])) {
                line = atoi(a + 1);
                continue;
            }
            struct stat st;
            if (opts && !strcmp(a, "-")) {
                char *s;
                size_t n;
                if (isatty(0))
                    fail("%s", "nothing is piped to standard input");
                Buf *b = buf_new();
                if (!read_all(0, 0, &s, &n) || !buf_fill(b, s, n, false))
                    fail("cannot read standard input: %s", strerror(errno));
                b->lang = lang_find(b);
                b->saved = -1; /* ask before it is lost */
                if (nbuf < MAXBUF)
                    add_buf(b);
                set_pos(b, line - 1, 0);
            } else if (stat(a, &st) == 0 && S_ISDIR(st.st_mode)) {
                start_dir = a;
            } else if (!open_path(a, line)) {
                snprintf(problem, sizeof problem, "Cannot open %.150s: %s", a, strerror(errno));
            }
            line = 0;
        }
    }
    const char *term = getenv("TERM");
    if (!isatty(1) || (term && !strcmp(term, "dumb")))
        fail("%s", "a terminal is needed (with ssh, use: ssh -t host dcedit FILE)");
    if (!isatty(0) && (tty_in = open("/dev/tty", O_RDWR | O_CLOEXEC)) < 0)
        fail("%s", "cannot open /dev/tty");
    if (!nbuf) {
        if (problem[0])
            fail("%s", problem);
        bufs[nbuf++] = buf_new();
        last = last || (cfg.session && !start_dir && session_exists());
    } else if (problem[0]) {
        say(true, "%s", problem);
    }
    curbuf = 0;
    signals_init();
    colors_init();
    term_start();
    for (int i = 0; i < nbuf; i++) /* +LINE: the window size is known now */
        bufs[i]->top = bufs[i]->c.y ? imax(bufs[i]->c.y - text_h() / 2, 0) : 0;
    for (int i = 0; i < nbuf; i++)
        if (bufs[i]->path || (nbuf == 1 && !is_dirty(bufs[i]))) {
            curbuf = i;
            backup_offer(bufs[i]);
        }
    curbuf = 0;
    if (last) {
        bool files = bufs[0]->path != NULL;
        session_open();
        if (files) /* those that were named come first */
            set_cur(0);
    }
    for (int i = 0; i < nbuf && follow; i++)
        if (bufs[i]->exists && !is_dirty(bufs[i])) {
            bufs[i]->tail = true;
            to_end(&bufs[i]->c, bufs[i]);
        }
    if (start_dir) {
        char p[PATH_MAX];
        if (file_dialog(false, start_dir, NULL, p, sizeof p))
            open_path(p, 0);
    }
    while (!quitting) {
        if (!input_pending()) {
            draw_all(-1, NULL);
            screen_flush();
        }
        Ev e;
        macro_mark = nmacro;
        in_editor = true;
        get_event(&e);
        in_editor = false;
        handle(&e);
    }
    term_restore();
    for (int i = 0; i < nbuf; i++) {
        backup_remove(bufs[i]);
        if (i != curbuf)
            history_note(bufs[i]);
    }
    history_note(cur());
    session_save();
#ifdef __SANITIZE_ADDRESS__ /* let the leak checker see only real leaks */
    for (int i = 0; i < nbuf; i++)
        buf_free(bufs[i]);
    while (nhist)
        history_drop(nhist - 1);
    macro_cut(0);
    free(macro);
    free(match);
    folder_clear();
    free(gs.todo), free(gs.queue), free(gs.file), free(gs.row);
    free(back), free(front), free(out.s), free(paste.s), free(clip.s), free(folded.s);
    back = front = NULL;
#endif
    return 0;
}
