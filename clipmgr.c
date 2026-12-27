/*
 * clipmgr - tiny persistent clipboard manager for X11 (JWM, Openbox, ...)
 *
 *  - Lives in the system tray (freedesktop System Tray / XEmbed protocol)
 *  - Records everything copied to the CLIPBOARD selection
 *  - Click the tray icon for a popup list; pick an entry to copy it again
 *  - Keeps the clipboard alive after the source app exits
 *  - History is stored on disk, so it survives restarts of clipmgr
 *
 * Build:  gcc -O2 -Wall -o clipmgr clipmgr.c -lX11 -lXfixes
 * Run:    clipmgr &
 * Signal: kill -USR1 $(pidof clipmgr)   opens the popup at the mouse pointer
 *         (handy for binding to a hotkey in ~/.jwmrc)
 */
#define _DEFAULT_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/extensions/Xfixes.h>

#define MAX_HISTORY      100
#define MAX_ENTRY_BYTES  (256 * 1024)
#define MENU_MAX_VISIBLE 20
#define MENU_W           380
#define ROW_H            24
#define LABEL_CHARS      48

/* ------------------------------------------------------------------ */
/* History                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    char  *text;
    size_t len;
} Entry;

static Entry hist[MAX_HISTORY];
static int   nhist;
static char  hist_path[PATH_MAX];
static char  lock_path[PATH_MAX];

static void mkdir_p(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0700);
            *p = '/';
        }
    }
    mkdir(tmp, 0700);
}

static void setup_paths(void)
{
    const char *xdg = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    char dir[PATH_MAX - 16];

    if (xdg && *xdg)
        snprintf(dir, sizeof dir, "%s/clipmgr", xdg);
    else if (home && *home)
        snprintf(dir, sizeof dir, "%s/.local/share/clipmgr", home);
    else {
        fprintf(stderr, "clipmgr: cannot determine data directory\n");
        exit(1);
    }
    mkdir_p(dir);
    snprintf(hist_path, sizeof hist_path, "%s/history", dir);
    snprintf(lock_path, sizeof lock_path, "%s/lock", dir);
}

/* On-disk format: "<byte length>\n<raw bytes>\n", newest entry first. */
static void hist_save(void)
{
    char tmp[PATH_MAX + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", hist_path);

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return;
    FILE *f = fdopen(fd, "wb");
    if (!f) {
        close(fd);
        return;
    }
    for (int i = 0; i < nhist; i++) {
        fprintf(f, "%zu\n", hist[i].len);
        fwrite(hist[i].text, 1, hist[i].len, f);
        fputc('\n', f);
    }
    fflush(f);
    fsync(fileno(f));
    if (fclose(f) == 0)
        rename(tmp, hist_path);
    else
        unlink(tmp);
}

static void hist_load(void)
{
    FILE *f = fopen(hist_path, "rb");
    if (!f)
        return;
    char line[64];
    while (nhist < MAX_HISTORY && fgets(line, sizeof line, f)) {
        char *end;
        unsigned long n = strtoul(line, &end, 10);
        if (end == line || n == 0 || n > MAX_ENTRY_BYTES)
            break;
        char *buf = malloc(n + 1);
        if (!buf)
            break;
        if (fread(buf, 1, n, f) != n) {
            free(buf);
            break;
        }
        buf[n] = 0;
        fgetc(f); /* trailing newline */
        hist[nhist].text = buf;
        hist[nhist].len = n;
        nhist++;
    }
    fclose(f);
}

static int hist_find(const char *t, size_t len)
{
    for (int i = 0; i < nhist; i++)
        if (hist[i].len == len && memcmp(hist[i].text, t, len) == 0)
            return i;
    return -1;
}

static void hist_move_front(int i)
{
    if (i <= 0 || i >= nhist)
        return;
    Entry e = hist[i];
    memmove(&hist[1], &hist[0], (size_t)i * sizeof(Entry));
    hist[0] = e;
}

static void hist_add(const char *data, size_t len)
{
    size_t i;
    for (i = 0; i < len; i++)
        if (!isspace((unsigned char)data[i]))
            break;
    if (i == len)
        return; /* blank / whitespace only */

    int f = hist_find(data, len);
    if (f == 0)
        return;
    if (f > 0) {
        hist_move_front(f);
        hist_save();
        return;
    }

    char *copy = malloc(len + 1);
    if (!copy)
        return;
    memcpy(copy, data, len);
    copy[len] = 0;

    if (nhist == MAX_HISTORY) {
        free(hist[nhist - 1].text);
        nhist--;
    }
    memmove(&hist[1], &hist[0], (size_t)nhist * sizeof(Entry));
    hist[0].text = copy;
    hist[0].len = len;
    nhist++;
    hist_save();
}

static void hist_clear(void)
{
    for (int i = 0; i < nhist; i++)
        free(hist[i].text);
    nhist = 0;
}

/* Single-line, UTF-8-safe label for the menu. */
static void make_label(const Entry *e, char *out, size_t cap)
{
    size_t o = 0;
    int chars = 0, space = 1;
    for (size_t i = 0; i < e->len && o + 8 < cap; i++) {
        unsigned char c = (unsigned char)e->text[i];
        if (c <= ' ' || c == 0x7f) {
            if (!space) {
                out[o++] = ' ';
                space = 1;
            }
            continue;
        }
        if ((c & 0xC0) != 0x80) { /* start of a code point */
            if (chars >= LABEL_CHARS) {
                memcpy(out + o, "\xe2\x80\xa6", 3); /* ellipsis */
                o += 3;
                break;
            }
            chars++;
        }
        out[o++] = (char)c;
        space = 0;
    }
    if (o && out[o - 1] == ' ')
        o--;
    out[o] = 0;
}

/* ------------------------------------------------------------------ */
/* X11 state                                                           */
/* ------------------------------------------------------------------ */

static Display *dpy;
static int      scr;
static Window   root;
static Window   selwin;      /* hidden window: owns selection, receives data */
static Window   icon;        /* tray icon window */
static Window   menu_win;
static GC       gc;
static XFontSet fontset;
static int      font_h, font_y;

static Atom a_clipboard, a_utf8, a_targets, a_text, a_prop, a_incr;
static Atom a_plain, a_plain_utf8, a_opcode, a_xembed_info;

static int xfixes_base;

static unsigned long c_menu_bg, c_text, c_dim, c_border, c_sel, c_sel_text;

static int  icon_w = 24, icon_h = 24;
static int  docked;
static time_t last_dock;

static char  *own_text;
static size_t own_len;

static volatile sig_atomic_t running = 1;
static volatile sig_atomic_t want_menu;

static int menu_open, menu_w = MENU_W, menu_h, menu_hover = -1, menu_scroll;

enum { ACT_NONE, ACT_ENTRY, ACT_CLEAR, ACT_QUIT };

static int xerr(Display *d, XErrorEvent *e)
{
    (void)d;
    (void)e;
    return 0; /* windows come and go; never crash on BadWindow etc. */
}

static unsigned long color(const char *name)
{
    XColor c, e;
    if (!XAllocNamedColor(dpy, DefaultColormap(dpy, scr), name, &c, &e))
        return BlackPixel(dpy, scr);
    return c.pixel;
}

/* ------------------------------------------------------------------ */
/* Selection handling                                                  */
/* ------------------------------------------------------------------ */

static void set_clipboard(void)
{
    if (nhist == 0)
        return;
    char *copy = malloc(hist[0].len + 1);
    if (!copy)
        return;
    memcpy(copy, hist[0].text, hist[0].len);
    copy[hist[0].len] = 0;
    free(own_text);
    own_text = copy;
    own_len = hist[0].len;
    XSetSelectionOwner(dpy, a_clipboard, selwin, CurrentTime);
}

static void release_clipboard(void)
{
    free(own_text);
    own_text = NULL;
    own_len = 0;
    if (XGetSelectionOwner(dpy, a_clipboard) == selwin)
        XSetSelectionOwner(dpy, a_clipboard, None, CurrentTime);
}

static void request_clipboard(void)
{
    XConvertSelection(dpy, a_clipboard, a_utf8, a_prop, selwin, CurrentTime);
}

static void on_selection_notify(XSelectionEvent *e)
{
    if (e->selection != a_clipboard)
        return;
    if (e->property == None) {
        if (e->target == a_utf8) /* owner can't do UTF8, try Latin-1 */
            XConvertSelection(dpy, a_clipboard, XA_STRING, a_prop, selwin,
                              CurrentTime);
        return;
    }

    Atom type;
    int fmt;
    unsigned long n, after;
    unsigned char *data = NULL;

    if (XGetWindowProperty(dpy, selwin, e->property, 0, MAX_ENTRY_BYTES / 4 + 1,
                           True, AnyPropertyType, &type, &fmt, &n, &after,
                           &data) != Success)
        return;
    if (!data)
        return;

    /* INCR (huge) transfers and truncated data are ignored on purpose. */
    if (type != a_incr && fmt == 8 && n > 0 && after == 0) {
        if (type == XA_STRING) { /* Latin-1 -> UTF-8 */
            char *u = malloc(n * 2 + 1);
            if (u) {
                size_t o = 0;
                for (unsigned long i = 0; i < n; i++) {
                    unsigned char c = data[i];
                    if (c < 0x80) {
                        u[o++] = (char)c;
                    } else {
                        u[o++] = (char)(0xC0 | (c >> 6));
                        u[o++] = (char)(0x80 | (c & 0x3F));
                    }
                }
                hist_add(u, o);
                free(u);
            }
        } else {
            hist_add((char *)data, n);
        }
    }
    XFree(data);
}

static void on_selection_request(XSelectionRequestEvent *rq)
{
    XSelectionEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.type = SelectionNotify;
    ev.display = rq->display;
    ev.requestor = rq->requestor;
    ev.selection = rq->selection;
    ev.target = rq->target;
    ev.time = rq->time;
    ev.property = None;

    Atom prop = rq->property ? rq->property : rq->target;

    if (rq->selection == a_clipboard && own_text) {
        if (rq->target == a_targets) {
            Atom t[] = { a_targets, a_utf8, XA_STRING, a_text, a_plain_utf8,
                         a_plain };
            XChangeProperty(dpy, rq->requestor, prop, XA_ATOM, 32,
                            PropModeReplace, (unsigned char *)t,
                            (int)(sizeof t / sizeof t[0]));
            ev.property = prop;
        } else if (rq->target == a_utf8 || rq->target == a_text ||
                   rq->target == a_plain_utf8) {
            XChangeProperty(dpy, rq->requestor, prop, a_utf8, 8,
                            PropModeReplace, (unsigned char *)own_text,
                            (int)own_len);
            ev.property = prop;
        } else if (rq->target == XA_STRING || rq->target == a_plain) {
            XChangeProperty(dpy, rq->requestor, prop, XA_STRING, 8,
                            PropModeReplace, (unsigned char *)own_text,
                            (int)own_len);
            ev.property = prop;
        }
    }
    XSendEvent(dpy, rq->requestor, False, NoEventMask, (XEvent *)&ev);
}

static void on_xfixes(XFixesSelectionNotifyEvent *e)
{
    if (e->selection != a_clipboard)
        return;

    /* The owner window was destroyed or its client disconnected (e.g. the
     * browser was closed): the selection is now ownerless, so take it over
     * with the newest history entry. */
    if (e->subtype != XFixesSetSelectionOwnerNotify) {
        if (nhist > 0 && XGetSelectionOwner(dpy, a_clipboard) == None)
            set_clipboard();
        return;
    }

    if (e->owner == selwin)
        return;
    if (e->owner == None) {
        if (nhist > 0)
            set_clipboard();
        return;
    }
    request_clipboard();
}

/* ------------------------------------------------------------------ */
/* Tray icon                                                           */
/* ------------------------------------------------------------------ */

/* --- modern anti-aliased icon, rendered in software ------------------ */

static unsigned mask_shift(unsigned long m)
{
    unsigned s = 0;
    while (m && !(m & 1)) { m >>= 1; s++; }
    return s;
}

static unsigned mask_bits(unsigned long m)
{
    unsigned b = 0;
    while (m && !(m & 1)) m >>= 1;
    while (m & 1) { b++; m >>= 1; }
    return b;
}

/* signed distance to a rounded rectangle (negative = inside) */
static float rr(float px, float py, float x0, float y0, float x1, float y1,
                float r)
{
    float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
    float hx = (x1 - x0) * 0.5f - r, hy = (y1 - y0) * 0.5f - r;
    float qx = fabsf(px - cx) - hx, qy = fabsf(py - cy) - hy;
    float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
    float m = qx > qy ? qx : qy;
    if (m > 0) m = 0;
    return sqrtf(ox * ox + oy * oy) + m - r;
}

/* Colour of the icon at (u,v) in a 0..1 square; returns 0 if transparent. */
static int icon_sample(float u, float v, float *r, float *g, float *b)
{
    if (rr(u, v, 0.04f, 0.04f, 0.96f, 0.96f, 0.26f) > 0)
        return 0;

    /* badge: blue -> violet vertical gradient */
    *r = 84 + (112 - 84) * v;
    *g = 168 + (82 - 168) * v;
    *b = 255 + (240 - 255) * v;
    float br = *r, bg = *g, bb = *b;

    if (rr(u, v, 0.27f, 0.24f, 0.73f, 0.80f, 0.07f) <= 0)       /* paper */
        *r = *g = *b = 255;
    if (rr(u, v, 0.34f, 0.11f, 0.66f, 0.33f, 0.08f) <= 0) {     /* notch */
        *r = br; *g = bg; *b = bb;
    }
    if (rr(u, v, 0.38f, 0.14f, 0.62f, 0.30f, 0.05f) <= 0)      /* clip */
        *r = *g = *b = 255;
    if (rr(u, v, 0.45f, 0.19f, 0.55f, 0.25f, 0.03f) <= 0) {     /* slot */
        *r = br; *g = bg; *b = bb;
    }
    if (rr(u, v, 0.35f, 0.42f, 0.65f, 0.47f, 0.025f) <= 0 ||    /* text */
        rr(u, v, 0.35f, 0.54f, 0.65f, 0.59f, 0.025f) <= 0 ||
        rr(u, v, 0.35f, 0.66f, 0.54f, 0.71f, 0.025f) <= 0) {
        *r = 110; *g = 120; *b = 240;
    }
    return 1;
}

static void draw_icon(void)
{
    if (!icon || icon_w < 1 || icon_h < 1)
        return;
    int w = icon_w, h = icon_h;
    Visual *vis = DefaultVisual(dpy, scr);

    XClearWindow(dpy, icon);
    if (vis->class != TrueColor && vis->class != DirectColor) {
        XSetForeground(dpy, gc, WhitePixel(dpy, scr));
        XFillRectangle(dpy, icon, gc, w / 4, h / 4, (unsigned)w / 2,
                       (unsigned)h / 2);
        return;
    }
    XSync(dpy, False);

    /* Grab what the tray painted behind us so edges blend perfectly. */
    XImage *bgimg = XGetImage(dpy, icon, 0, 0, (unsigned)w, (unsigned)h,
                              AllPlanes, ZPixmap);

    XImage *out = XCreateImage(dpy, vis, (unsigned)DefaultDepth(dpy, scr),
                               ZPixmap, 0, NULL, (unsigned)w, (unsigned)h, 32, 0);
    if (!out) {
        if (bgimg) XDestroyImage(bgimg);
        return;
    }
    out->data = malloc((size_t)out->bytes_per_line * (size_t)h);
    if (!out->data) {
        XDestroyImage(out);
        if (bgimg) XDestroyImage(bgimg);
        return;
    }

    unsigned rs = mask_shift(vis->red_mask),   rb = mask_bits(vis->red_mask);
    unsigned gs = mask_shift(vis->green_mask), gb = mask_bits(vis->green_mask);
    unsigned bs = mask_shift(vis->blue_mask),  bb = mask_bits(vis->blue_mask);

    int s = w < h ? w : h;
    int ox = (w - s) / 2, oy = (h - s) / 2;
    enum { N = 4 };

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float bgr = 48, bgg = 48, bgb = 48;
            if (bgimg) {
                unsigned long p = XGetPixel(bgimg, x, y);
                bgr = (float)((p & vis->red_mask) >> rs) * 255.0f /
                      (float)((1u << rb) - 1);
                bgg = (float)((p & vis->green_mask) >> gs) * 255.0f /
                      (float)((1u << gb) - 1);
                bgb = (float)((p & vis->blue_mask) >> bs) * 255.0f /
                      (float)((1u << bb) - 1);
            }

            float sr = 0, sg = 0, sb = 0;
            int cov = 0;
            for (int j = 0; j < N; j++) {
                for (int i = 0; i < N; i++) {
                    float u = ((float)(x - ox) + ((float)i + 0.5f) / N) / (float)s;
                    float v = ((float)(y - oy) + ((float)j + 0.5f) / N) / (float)s;
                    float r, g, b;
                    if (icon_sample(u, v, &r, &g, &b)) {
                        sr += r; sg += g; sb += b;
                        cov++;
                    }
                }
            }
            float a = (float)cov / (N * N);
            float fr = sr / N / N + bgr * (1 - a);
            float fg = sg / N / N + bgg * (1 - a);
            float fb = sb / N / N + bgb * (1 - a);

            unsigned long px =
                ((unsigned long)(fr * ((1u << rb) - 1) / 255.0f + 0.5f) << rs) |
                ((unsigned long)(fg * ((1u << gb) - 1) / 255.0f + 0.5f) << gs) |
                ((unsigned long)(fb * ((1u << bb) - 1) / 255.0f + 0.5f) << bs);
            XPutPixel(out, x, y, px);
        }
    }

    XPutImage(dpy, icon, gc, out, 0, 0, 0, 0, (unsigned)w, (unsigned)h);
    XDestroyImage(out);
    if (bgimg)
        XDestroyImage(bgimg);
    XFlush(dpy);
}

static void create_icon(void)
{
    icon = XCreateSimpleWindow(dpy, root, 0, 0, (unsigned)icon_w,
                               (unsigned)icon_h, 0, 0, 0);
    XSetWindowBackgroundPixmap(dpy, icon, ParentRelative);
    XSelectInput(dpy, icon,
                 ExposureMask | ButtonPressMask | StructureNotifyMask);

    unsigned long info[2] = { 0, 1 }; /* XEMBED version 0, XEMBED_MAPPED */
    XChangeProperty(dpy, icon, a_xembed_info, a_xembed_info, 32,
                    PropModeReplace, (unsigned char *)info, 2);

    XClassHint ch = { "clipmgr", "Clipmgr" };
    XSetClassHint(dpy, icon, &ch);
    XStoreName(dpy, icon, "clipmgr");

    docked = 0;
    last_dock = 0;
}

static int dock_icon(void)
{
    char name[40];
    snprintf(name, sizeof name, "_NET_SYSTEM_TRAY_S%d", scr);
    Window mgr = XGetSelectionOwner(dpy, XInternAtom(dpy, name, False));
    if (mgr == None)
        return 0;

    XClientMessageEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.type = ClientMessage;
    ev.window = mgr;
    ev.message_type = a_opcode;
    ev.format = 32;
    ev.data.l[0] = CurrentTime;
    ev.data.l[1] = 0; /* SYSTEM_TRAY_REQUEST_DOCK */
    ev.data.l[2] = (long)icon;
    XSendEvent(dpy, mgr, False, NoEventMask, (XEvent *)&ev);
    XMapWindow(dpy, icon);
    XFlush(dpy);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Popup menu                                                          */
/* ------------------------------------------------------------------ */

static int menu_nent(void)
{
    return nhist < MENU_MAX_VISIBLE ? nhist : MENU_MAX_VISIBLE;
}

static int menu_rows(void)
{
    int ne = menu_nent();
    return (ne ? ne : 1) + 2;
}

static int row_action(int row, int *idx)
{
    int ne = menu_nent(), base = ne ? ne : 1;
    if (row < 0)
        return ACT_NONE;
    if (row < ne) {
        *idx = menu_scroll + row;
        return ACT_ENTRY;
    }
    if (row == base)
        return ACT_CLEAR;
    if (row == base + 1)
        return ACT_QUIT;
    return ACT_NONE;
}

static int row_at(int x, int y)
{
    if (x < 0 || x >= menu_w || y < 1 || y >= menu_h - 1)
        return -1;
    return (y - 1) / ROW_H;
}

static void draw_menu(void)
{
    if (!menu_open)
        return;
    int rows = menu_rows(), ne = menu_nent(), base = ne ? ne : 1;

    XSetForeground(dpy, gc, c_menu_bg);
    XFillRectangle(dpy, menu_win, gc, 0, 0, (unsigned)menu_w, (unsigned)menu_h);
    XSetForeground(dpy, gc, c_border);
    XDrawRectangle(dpy, menu_win, gc, 0, 0, (unsigned)menu_w - 1,
                   (unsigned)menu_h - 1);

    for (int i = 0; i < rows; i++) {
        int y = 1 + i * ROW_H, idx = 0;
        int act = row_action(i, &idx);
        char label[256];
        const char *txt;
        unsigned long fg = c_text;

        if (act == ACT_ENTRY) {
            make_label(&hist[idx], label, sizeof label);
            txt = label;
        } else if (act == ACT_CLEAR) {
            txt = "Clear history";
        } else if (act == ACT_QUIT) {
            txt = "Quit";
        } else {
            txt = "(clipboard history is empty)";
            fg = c_dim;
        }

        if (i == menu_hover && act != ACT_NONE) {
            XSetForeground(dpy, gc, c_sel);
            XFillRectangle(dpy, menu_win, gc, 1, y, (unsigned)menu_w - 2, ROW_H);
            fg = c_sel_text;
        }
        if (i == base) {
            XSetForeground(dpy, gc, c_border);
            XDrawLine(dpy, menu_win, gc, 4, y, menu_w - 5, y);
        }
        XSetForeground(dpy, gc, fg);
        Xutf8DrawString(dpy, menu_win, fontset, gc, 10,
                        y + (ROW_H - font_h) / 2 - font_y, txt,
                        (int)strlen(txt));
    }
    XFlush(dpy);
}

static void close_menu(void)
{
    if (!menu_open)
        return;
    XUngrabPointer(dpy, CurrentTime);
    XUngrabKeyboard(dpy, CurrentTime);
    XDestroyWindow(dpy, menu_win);
    menu_open = 0;
    menu_win = None;
    XFlush(dpy);
}

static void open_menu(int at_pointer)
{
    if (menu_open)
        return;
    int sw = DisplayWidth(dpy, scr), sh = DisplayHeight(dpy, scr);

    menu_scroll = 0;
    menu_hover = -1;
    menu_w = MENU_W;
    menu_h = menu_rows() * ROW_H + 2;

    int x, y;
    if (!at_pointer && icon && docked) {
        int ix, iy;
        Window ch;
        XTranslateCoordinates(dpy, icon, root, 0, 0, &ix, &iy, &ch);
        x = ix;
        y = (iy > sh / 2) ? iy - menu_h : iy + icon_h;
    } else {
        Window r, c;
        int wx, wy;
        unsigned m;
        XQueryPointer(dpy, root, &r, &c, &x, &y, &wx, &wy, &m);
    }
    if (x + menu_w > sw) x = sw - menu_w;
    if (x < 0) x = 0;
    if (y + menu_h > sh) y = sh - menu_h;
    if (y < 0) y = 0;

    XSetWindowAttributes a;
    a.override_redirect = True;
    a.background_pixel = c_menu_bg;
    a.event_mask = ExposureMask | ButtonPressMask | PointerMotionMask |
                   KeyPressMask;
    menu_win = XCreateWindow(dpy, root, x, y, (unsigned)menu_w,
                             (unsigned)menu_h, 0, CopyFromParent, InputOutput,
                             CopyFromParent,
                             CWOverrideRedirect | CWBackPixel | CWEventMask, &a);
    XMapRaised(dpy, menu_win);

    int ok = 0;
    for (int i = 0; i < 20; i++) {
        if (XGrabPointer(dpy, menu_win, True,
                         ButtonPressMask | ButtonReleaseMask |
                             PointerMotionMask,
                         GrabModeAsync, GrabModeAsync, None, None,
                         CurrentTime) == GrabSuccess) {
            ok = 1;
            break;
        }
        usleep(10000);
    }
    if (!ok) {
        XDestroyWindow(dpy, menu_win);
        menu_win = None;
        return;
    }
    XGrabKeyboard(dpy, menu_win, True, GrabModeAsync, GrabModeAsync,
                  CurrentTime);
    menu_open = 1;
    draw_menu();
}

static void activate(int row)
{
    int idx = 0;
    switch (row_action(row, &idx)) {
    case ACT_ENTRY:
        hist_move_front(idx);
        set_clipboard();
        hist_save();
        close_menu();
        break;
    case ACT_CLEAR:
        hist_clear();
        release_clipboard();
        hist_save();
        close_menu();
        break;
    case ACT_QUIT:
        running = 0;
        close_menu();
        break;
    default:
        break;
    }
}

static void move_hover(int dir)
{
    int rows = menu_rows(), idx;
    int r = menu_hover;
    for (int i = 0; i < rows; i++) {
        r = (r + dir + rows) % rows;
        if (menu_hover < 0 && dir < 0 && i == 0)
            r = rows - 1;
        if (row_action(r, &idx) != ACT_NONE) {
            menu_hover = r;
            return;
        }
    }
}

static void menu_event(XEvent *ev)
{
    switch (ev->type) {
    case Expose:
        if (ev->xexpose.count == 0)
            draw_menu();
        break;
    case MotionNotify: {
        int r = row_at(ev->xmotion.x, ev->xmotion.y);
        if (r != menu_hover) {
            menu_hover = r;
            draw_menu();
        }
        break;
    }
    case ButtonPress: {
        unsigned b = ev->xbutton.button;
        if (b == 4 || b == 5) {
            int max = nhist - menu_nent();
            if (b == 4 && menu_scroll > 0)
                menu_scroll--;
            else if (b == 5 && menu_scroll < max)
                menu_scroll++;
            draw_menu();
            break;
        }
        int r = row_at(ev->xbutton.x, ev->xbutton.y);
        if (r < 0)
            close_menu();
        else
            activate(r);
        break;
    }
    case KeyPress: {
        KeySym ks = XLookupKeysym(&ev->xkey, 0);
        if (ks == XK_Escape)
            close_menu();
        else if (ks == XK_Down)
            move_hover(1), draw_menu();
        else if (ks == XK_Up)
            move_hover(-1), draw_menu();
        else if ((ks == XK_Return || ks == XK_KP_Enter) && menu_hover >= 0)
            activate(menu_hover);
        break;
    }
    }
}

/* ------------------------------------------------------------------ */
/* Event dispatch / main                                               */
/* ------------------------------------------------------------------ */

static void dispatch(XEvent *ev)
{
    if (ev->type == xfixes_base + XFixesSelectionNotify) {
        on_xfixes((XFixesSelectionNotifyEvent *)ev);
        return;
    }

    switch (ev->type) {
    case SelectionNotify:
        on_selection_notify(&ev->xselection);
        break;
    case SelectionRequest:
        on_selection_request(&ev->xselectionrequest);
        break;
    case SelectionClear:
        if (ev->xselectionclear.selection == a_clipboard) {
            free(own_text);
            own_text = NULL;
            own_len = 0;
        }
        break;
    case Expose:
        if (ev->xexpose.window == icon && ev->xexpose.count == 0)
            draw_icon();
        else if (ev->xexpose.window == menu_win)
            menu_event(ev);
        break;
    case ConfigureNotify:
        if (ev->xconfigure.window == icon) {
            icon_w = ev->xconfigure.width;
            icon_h = ev->xconfigure.height;
            draw_icon();
        }
        break;
    case ReparentNotify:
        if (ev->xreparent.window == icon)
            docked = (ev->xreparent.parent != root);
        break;
    case DestroyNotify:
        if (ev->xdestroywindow.window == icon) {
            close_menu();
            create_icon();
        }
        break;
    case ButtonPress:
    case ButtonRelease:
    case MotionNotify:
    case KeyPress:
    case KeyRelease:
        if (menu_open) {
            if (ev->xany.window == menu_win)
                menu_event(ev);
            else if (ev->type == ButtonPress)
                close_menu(); /* clicked elsewhere (even on the icon) */
        } else if (ev->type == ButtonPress && ev->xany.window == icon) {
            open_menu(0);
        }
        break;
    }
}

static void on_signal(int sig)
{
    if (sig == SIGUSR1)
        want_menu = 1;
    else
        running = 0;
}

static void die(const char *msg)
{
    fprintf(stderr, "clipmgr: %s\n", msg);
    exit(1);
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        printf("clipmgr - tray clipboard manager for X11\n"
               "usage: clipmgr            (no options)\n"
               "  left/right click tray icon : show history\n"
               "  kill -USR1 <pid>           : show history at mouse pointer\n"
               "history file: ${XDG_DATA_HOME:-~/.local/share}/clipmgr/history\n");
        return strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0 ? 0 : 1;
    }

    setlocale(LC_ALL, "");
    if (!XSupportsLocale())
        setlocale(LC_ALL, "C");
    XSetLocaleModifiers("");

    setup_paths();
    int lfd = open(lock_path, O_RDWR | O_CREAT, 0600);
    if (lfd < 0 || flock(lfd, LOCK_EX | LOCK_NB) < 0)
        die("already running");
    hist_load();

    dpy = XOpenDisplay(NULL);
    if (!dpy)
        die("cannot open X display");
    XSetErrorHandler(xerr);
    scr = DefaultScreen(dpy);
    root = RootWindow(dpy, scr);

    a_clipboard   = XInternAtom(dpy, "CLIPBOARD", False);
    a_utf8        = XInternAtom(dpy, "UTF8_STRING", False);
    a_targets     = XInternAtom(dpy, "TARGETS", False);
    a_text        = XInternAtom(dpy, "TEXT", False);
    a_prop        = XInternAtom(dpy, "CLIPMGR_DATA", False);
    a_incr        = XInternAtom(dpy, "INCR", False);
    a_plain       = XInternAtom(dpy, "text/plain", False);
    a_plain_utf8  = XInternAtom(dpy, "text/plain;charset=utf-8", False);
    a_opcode      = XInternAtom(dpy, "_NET_SYSTEM_TRAY_OPCODE", False);
    a_xembed_info = XInternAtom(dpy, "_XEMBED_INFO", False);

    int xf_err;
    if (!XFixesQueryExtension(dpy, &xfixes_base, &xf_err))
        die("XFixes extension not available");

    char **missing = NULL, *def = NULL;
    int nmiss = 0;
    fontset = XCreateFontSet(dpy, "-*-*-medium-r-normal-*-14-*-*-*-*-*-*-*,*",
                             &missing, &nmiss, &def);
    if (!fontset)
        fontset = XCreateFontSet(dpy, "fixed", &missing, &nmiss, &def);
    if (missing)
        XFreeStringList(missing);
    if (!fontset)
        die("cannot load a font");
    XFontSetExtents *ext = XExtentsOfFontSet(fontset);
    font_h = ext->max_logical_extent.height;
    font_y = ext->max_logical_extent.y;

    c_menu_bg  = color("#f6f6f6");
    c_text     = color("#111111");
    c_dim      = color("#888888");
    c_border   = color("#9a9a9a");
    c_sel      = color("#3b82f6");
    c_sel_text = color("#ffffff");

    selwin = XCreateSimpleWindow(dpy, root, -10, -10, 1, 1, 0, 0, 0);
    gc = XCreateGC(dpy, root, 0, NULL);
    XFixesSelectSelectionInput(dpy, root, a_clipboard,
                               XFixesSetSelectionOwnerNotifyMask |
                               XFixesSelectionWindowDestroyNotifyMask |
                               XFixesSelectionClientCloseNotifyMask);

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);

    create_icon();

    /* Restore the last entry if nobody owns the clipboard, else grab it. */
    if (XGetSelectionOwner(dpy, a_clipboard) == None)
        set_clipboard();
    else
        request_clipboard();

    int xfd = ConnectionNumber(dpy);
    while (running) {
        while (XPending(dpy)) {
            XEvent ev;
            XNextEvent(dpy, &ev);
            dispatch(&ev);
        }
        if (!running)
            break;

        /* Safety net: if nobody owns the clipboard, keep the data alive. */
        if (nhist > 0 && XGetSelectionOwner(dpy, a_clipboard) == None)
            set_clipboard();

        if (want_menu) {
            want_menu = 0;
            open_menu(1);
        }
        if (!docked) {
            time_t now = time(NULL);
            if (now - last_dock >= 2) {
                last_dock = now;
                dock_icon();
            }
        }

        XFlush(dpy);
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(xfd, &fds);
        struct timeval tv = { 1, 0 };
        select(xfd + 1, &fds, NULL, NULL, &tv);
    }

    close_menu();
    hist_save();
    /* Anything we still own is lost on exit (inherent to X11), but the
     * history file keeps it and clipmgr restores it on next start. */
    XDestroyWindow(dpy, icon);
    XCloseDisplay(dpy);
    return 0;
}
