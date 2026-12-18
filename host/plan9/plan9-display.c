/* host/plan9/plan9-display.c - Plan 9 display support: */

/*
 * The emulated frame buffer in a window of the Plan 9 desk (rio or
 * pwm), written to /dev/draw directly; keyboard and mouse from
 * /dev/kbd and /dev/mouse, read by two cat processes into a pipe that
 * is polled; the generic display code (generic/display*.c) does the
 * rest, as for the SDL and RFB hosts.  The frame buffer is shown 2x on
 * a dense desk when the window has room for it, else 1x, and halved
 * only when the window is too small for 1x; the margins take the
 * desk's background colour.
 */

#include <tme/common.h>

/* includes: */
#include "plan9-impl.h"
#include <X11/keysym.h>
#include <p9_syscalls.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

/* macros: */
#define P9_CHAN_XRGB32		(0x68081828)
#define TME_PLAN9_NO_KEYSYM	(0)
#define P9_BORDER		(4)
#define P9_HIDDEN		(24)
#define P9_DRAW_CHUNK		(240 * 1024)
#define P9_CLIP_MIN		((tme_uint32_t) -0x3FFFFFFF)
#define P9_CLIP_MAX		((tme_uint32_t) 0x3FFFFFFF)

/* the Plan 9 keyboard runes we map (keyboard.h): */
#define P9_KF			(0xF000)
#define P9_KHOME		(P9_KF | 0x0D)
#define P9_KUP			(P9_KF | 0x0E)
#define P9_KPGUP		(P9_KF | 0x0F)
#define P9_KPRINT		(P9_KF | 0x10)
#define P9_KLEFT		(P9_KF | 0x11)
#define P9_KRIGHT		(P9_KF | 0x12)
#define P9_KPGDOWN		(P9_KF | 0x13)
#define P9_KINS			(P9_KF | 0x14)
#define P9_KALT			(P9_KF | 0x15)
#define P9_KSHIFT		(P9_KF | 0x16)
#define P9_KCTL			(P9_KF | 0x17)
#define P9_KEND			(P9_KF | 0x18)
#define P9_KDOWN		(0xF800)
#define P9_KCAPS		(0xF800 | 0x64)
#define P9_KALTGR		(0xF800 | 0x67)
#define P9_KMOD4		(0xF800 | 0x68)

/* the keysyms we can make, and their X names, which the keyboard map
   (sun-keyboards.txt) and the keyboard macros use: */
#define K(x) { XK_##x, #x }
static const struct { tme_keyboard_keyval_t keysym; const char *name; } _tme_plan9_keysyms[] = {
  K(space), K(exclam), K(quotedbl), K(numbersign), K(dollar), K(percent),
  K(ampersand), K(apostrophe), K(parenleft), K(parenright), K(asterisk), K(plus),
  K(comma), K(minus), K(period), K(slash), K(0), K(1), K(2), K(3), K(4), K(5),
  K(6), K(7), K(8), K(9), K(colon), K(semicolon), K(less), K(equal), K(greater),
  K(question), K(at), K(A), K(B), K(C), K(D), K(E), K(F), K(G), K(H), K(I), K(J),
  K(K), K(L), K(M), K(N), K(O), K(P), K(Q), K(R), K(S), K(T), K(U), K(V), K(W),
  K(X), K(Y), K(Z), K(bracketleft), K(backslash), K(bracketright),
  K(asciicircum), K(underscore), K(grave), K(a), K(b), K(c), K(d), K(e), K(f),
  K(g), K(h), K(i), K(j), K(k), K(l), K(m), K(n), K(o), K(p), K(q), K(r), K(s),
  K(t), K(u), K(v), K(w), K(x), K(y), K(z), K(braceleft), K(bar),
  K(braceright), K(asciitilde),
  K(BackSpace), K(Tab), K(Return), K(Escape), K(Delete), K(Home), K(Left),
  K(Up), K(Right), K(Down), K(Page_Up), K(Page_Down), K(End), K(Insert),
  K(Print), K(F1), K(F2), K(F3), K(F4), K(F5), K(F6), K(F7), K(F8), K(F9),
  K(F10), K(F11), K(F12), K(Shift_L), K(Shift_R), K(Control_L), K(Control_R),
  K(Caps_Lock), K(Meta_L), K(Meta_R), K(Alt_L), K(Alt_R),
};
#undef K

static char *
_tme_plan9_keyval_name(tme_keyboard_keyval_t keysym)
{
  unsigned int i;

  for (i = 0; i < TME_ARRAY_ELS(_tme_plan9_keysyms); i++) {
    if (_tme_plan9_keysyms[i].keysym == keysym) {
      return ((char *) _tme_plan9_keysyms[i].name);
    }
  }
  return (NULL);
}

static tme_keyboard_keyval_t
_tme_plan9_keyval_from_name(const char *name)
{
  unsigned int i;

  for (i = 0; i < TME_ARRAY_ELS(_tme_plan9_keysyms); i++) {
    if (!strcmp(_tme_plan9_keysyms[i].name, name)) {
      return (_tme_plan9_keysyms[i].keysym);
    }
  }
  return (TME_PLAN9_NO_KEYSYM);
}

/* this maps a Plan 9 keyboard rune to a keysym: */
static tme_keyboard_keyval_t
_tme_plan9_rune_keysym(tme_uint32_t rune)
{
  if (rune >= P9_KF + 1 && rune <= P9_KF + 12) {
    return (XK_F1 + (rune - (P9_KF + 1)));
  }
  switch (rune) {
  case '\b': return (XK_BackSpace);
  case '\t': return (XK_Tab);
  case '\n': case '\r': return (XK_Return);
  case 0x1b: return (XK_Escape);
  case 0x7f: return (XK_Delete);
  case P9_KHOME: return (XK_Home);
  case P9_KEND: return (XK_End);
  case P9_KUP: return (XK_Up);
  case P9_KDOWN: return (XK_Down);
  case P9_KLEFT: return (XK_Left);
  case P9_KRIGHT: return (XK_Right);
  case P9_KPGUP: return (XK_Page_Up);
  case P9_KPGDOWN: return (XK_Page_Down);
  case P9_KINS: return (XK_Insert);
  case P9_KPRINT: return (XK_Print);
  case P9_KSHIFT: return (XK_Shift_L);
  case P9_KCTL: return (XK_Control_L);
  case P9_KALT: return (XK_Meta_L);
  case P9_KALTGR: return (XK_Alt_R);
  case P9_KMOD4: return (XK_Meta_R);
  case P9_KCAPS: return (XK_Caps_Lock);
  default: break;
  }
  /* a control character is its letter, with Control already down: */
  if (rune < 0x20) {
    return (rune + '@' + ((rune >= 1 && rune <= 26) ? 0x20 : 0));
  }
  if (rune < 0x7f) {
    return (rune);
  }
  return (TME_PLAN9_NO_KEYSYM);
}

/* small files: */
static int
_tme_plan9_read_small(const char *path, char *buf, int size)
{
  int fd, n;

  buf[0] = '\0';
  fd = p9_open(path, P9_OREAD);
  if (fd < 0) {
    return (0);
  }
  n = p9_read(fd, buf, size - 1);
  p9_close(fd);
  if (n <= 0) {
    buf[0] = '\0';
    return (0);
  }
  for (; n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\0'); n--);
  buf[n] = '\0';
  return (n);
}

/* the user, for the srv file's name: */
int
_tme_plan9_read_user(char *buf, int size)
{
  return (_tme_plan9_read_small("/dev/user", buf, size) > 0);
}

static void
_tme_plan9_put32(tme_uint8_t *p, tme_uint32_t v)
{
  p[0] = v;
  p[1] = v >> 8;
  p[2] = v >> 16;
  p[3] = v >> 24;
}

/* the desk's background colour (rrggbbaa), from pwm's theme: */
static tme_uint32_t
_tme_plan9_theme_bg(void)
{
  char buf[4096], *p, *line;
  unsigned long rgb;

  if (!_tme_plan9_read_small("/mnt/wm/theme", buf, sizeof(buf))
      && !_tme_plan9_read_small("/dev/wm/theme", buf, sizeof(buf))) {
    return (0x262628FF);
  }
  for (line = buf; line != NULL && *line != '\0'; line = p) {
    p = strchr(line, '\n');
    if (p != NULL) {
      *p++ = '\0';
    }
    /* rrggbbaa, or rrggbb: */
    if (!strncmp(line, "color bg ", 9)) {
      rgb = strtoul(line + 9, &p, 16);
      if (p - (line + 9) <= 6) {
	rgb = (rgb << 8) | 0xFF;
      }
      return ((tme_uint32_t) rgb | 0xFF);
    }
  }
  return (0x262628FF);
}

/* whether the desk is dense (2x), as the Mac port decides it: */
static int
_tme_plan9_detect_hidpi(void)
{
  char buf[256], hdr[64];
  int font_h, w, h;
  const char *env;

  env = getenv("hidpi");
  if (env != NULL && env[0] != '\0' && strcmp(env, "auto")) {
    return (!(env[0] == '0' || env[0] == 'n' || env[0] == 'f'));
  }
  if (_tme_plan9_read_small("/env/displayscale", buf, sizeof(buf))) {
    if (!strcmp(buf, "2x") || !strcmp(buf, "2")) return (1);
    if (!strcmp(buf, "1x") || !strcmp(buf, "1")) return (0);
  }
  font_h = 0;
  if (_tme_plan9_read_small("/env/font", buf, sizeof(buf))
      && _tme_plan9_read_small(buf, hdr, sizeof(hdr))) {
    font_h = atoi(hdr);
  }
  if (font_h >= 20) {
    return (1);
  }
  w = h = 0;
  if (_tme_plan9_read_small("/dev/screen", hdr, 61) >= 60) {
    w = atoi(hdr + 36) - atoi(hdr + 12);
    h = atoi(hdr + 48) - atoi(hdr + 24);
  }
  return (w >= 2000 || h >= 1200 || (w >= 1600 && font_h >= 18));
}

/* the window's name, unless this is the whole screen: */
static int
_tme_plan9_winname(char *buf, int size)
{
  if (!_tme_plan9_read_small("/dev/winname", buf, size)
      || !strcmp(buf, "screen")
      || !strncmp(buf, "noborder.screen", 15)) {
    buf[0] = '\0';
    return (0);
  }
  return (1);
}

/* this parses /dev/draw/new or ctl: */
static int
_tme_plan9_draw_info(const char *info, int n, int *id, int *minx, int *miny, int *maxx, int *maxy)
{
  char field[13];
  int values[8], i;

  if (n < 12 * 8) {
    return (FALSE);
  }
  for (i = 0; i < 8; i++) {
    memcpy(field, info + i * 12, 12);
    field[12] = '\0';
    values[i] = atoi(field);
  }
  if (id) *id = values[0];
  if (minx) *minx = values[4];
  if (miny) *miny = values[5];
  if (maxx) *maxx = values[6];
  if (maxy) *maxy = values[7];
  return (TRUE);
}

static void
_tme_plan9_draw_close(struct tme_plan9_display *display)
{
  if (display->draw_data >= 0) p9_close(display->draw_data);
  if (display->draw_ctl >= 0) p9_close(display->draw_ctl);
  display->draw_data = display->draw_ctl = -1;
  display->attached = FALSE;
}

/* this allocates an image on the connection: */
static int
_tme_plan9_draw_alloc(struct tme_plan9_display *display, tme_uint32_t id, int repl, int w, int h, tme_uint32_t color)
{
  tme_uint8_t b[51];

  b[0] = 'b';
  _tme_plan9_put32(b + 1, id);
  _tme_plan9_put32(b + 5, 0);
  b[9] = 0;
  _tme_plan9_put32(b + 10, P9_CHAN_XRGB32);
  b[14] = repl;
  _tme_plan9_put32(b + 15, 0);
  _tme_plan9_put32(b + 19, 0);
  _tme_plan9_put32(b + 23, w);
  _tme_plan9_put32(b + 27, h);
  _tme_plan9_put32(b + 31, repl ? P9_CLIP_MIN : 0);
  _tme_plan9_put32(b + 35, repl ? P9_CLIP_MIN : 0);
  _tme_plan9_put32(b + 39, repl ? P9_CLIP_MAX : (tme_uint32_t) w);
  _tme_plan9_put32(b + 43, repl ? P9_CLIP_MAX : (tme_uint32_t) h);
  _tme_plan9_put32(b + 47, color);
  return (p9_write(display->draw_data, b, sizeof(b)) == sizeof(b));
}

/* this attaches to the window (image 1), with a scratch image (2)
   and an opaque mask (3), as the Mac port does: */
static int
_tme_plan9_draw_attach(struct tme_plan9_display *display)
{
  char info[160], name[128], path[64];
  tme_uint8_t n[140];
  int ctl, data, id, minx, miny, maxx, maxy, len, attempt;

  _tme_plan9_draw_close(display);
  display->has_winname = _tme_plan9_winname(name, sizeof(name));
  for (attempt = 0; attempt < 6; attempt++) {
    if (attempt > 0) {
      p9_sleep(5);
      display->has_winname = _tme_plan9_winname(name, sizeof(name));
    }
    ctl = p9_open("/dev/draw/new", P9_ORDWR);
    if (ctl < 0) {
      return (FALSE);
    }
    len = p9_read(ctl, info, sizeof(info) - 1);
    if (!_tme_plan9_draw_info(info, len, &id, &minx, &miny, &maxx, &maxy)) {
      p9_close(ctl);
      continue;
    }
    snprintf(path, sizeof(path), "/dev/draw/%d/data", id);
    data = p9_open(path, P9_ORDWR);
    if (data < 0) {
      p9_close(ctl);
      continue;
    }
    if (display->has_winname) {
      len = strlen(name);
      n[0] = 'n';
      _tme_plan9_put32(n + 1, 1);
      n[5] = len;
      memcpy(n + 6, name, len);
      if (p9_write(data, n, 6 + len) <= 0
	  || !_tme_plan9_draw_info(info, p9_read(ctl, info, sizeof(info) - 1), NULL, &minx, &miny, &maxx, &maxy)
	  || maxx <= minx || maxy <= miny) {
	p9_close(data);
	p9_close(ctl);
	continue;
      }
      /* a hidden tab of pwm has a tiny placeholder image: */
      display->hidden = ((maxx - minx) < P9_HIDDEN || (maxy - miny) < P9_HIDDEN);
      if (!display->hidden && strncmp(name, "noborder", 8)) {
	minx += P9_BORDER; miny += P9_BORDER;
	maxx -= P9_BORDER; maxy -= P9_BORDER;
      }
      snprintf(display->winname, sizeof(display->winname), "%s", name);
    }
    display->draw_ctl = ctl;
    display->draw_data = data;
    display->win_minx = minx; display->win_miny = miny;
    display->win_maxx = maxx; display->win_maxy = maxy;
    display->margin_rgba = _tme_plan9_theme_bg();
    display->hidpi = _tme_plan9_detect_hidpi();
    if (!_tme_plan9_draw_alloc(display, 2, 0, maxx - minx, maxy - miny, display->margin_rgba)
	|| !_tme_plan9_draw_alloc(display, 3, 1, 1, 1, 0xFFFFFFFF)) {
      _tme_plan9_draw_close(display);
      return (FALSE);
    }
    display->attached = TRUE;
    display->clear = TRUE;
    display->attaches++;
    return (TRUE);
  }
  return (FALSE);
}

/* this draws image 2's rectangle r (window-relative) onto the window: */
static unsigned int
_tme_plan9_draw_d(struct tme_plan9_display *display, tme_uint8_t *p, tme_uint32_t src,
		  int x0, int y0, int x1, int y1, int sx, int sy)
{
  p[0] = 'd';
  _tme_plan9_put32(p + 1, display->has_winname ? 1 : 0);
  _tme_plan9_put32(p + 5, src);
  _tme_plan9_put32(p + 9, 3);
  _tme_plan9_put32(p + 13, display->win_minx + x0);
  _tme_plan9_put32(p + 17, display->win_miny + y0);
  _tme_plan9_put32(p + 21, display->win_minx + x1);
  _tme_plan9_put32(p + 25, display->win_miny + y1);
  _tme_plan9_put32(p + 29, sx);
  _tme_plan9_put32(p + 33, sy);
  _tme_plan9_put32(p + 37, 0);
  _tme_plan9_put32(p + 41, 0);
  return (45);
}

/* this fills the window with the margin colour: */
static void
_tme_plan9_draw_clear(struct tme_plan9_display *display)
{
  tme_uint8_t b[64];
  unsigned int n;

  if (!_tme_plan9_draw_alloc(display, 4, 1, 1, 1, display->margin_rgba)) {
    _tme_plan9_draw_close(display);
    return;
  }
  n = _tme_plan9_draw_d(display, b, 4, 0, 0,
			display->win_maxx - display->win_minx,
			display->win_maxy - display->win_miny, 0, 0);
  b[n++] = 'f';
  _tme_plan9_put32(b + n, 4);
  n += 4;
  b[n++] = 'v';
  if (p9_write(display->draw_data, b, n) != (int) n) {
    _tme_plan9_draw_close(display);
  }
  display->clear = FALSE;
}

/* the mean of two pixels, a channel at a time: */
#define _TME_PLAN9_MEAN(a, b)	((((a) >> 1) & 0x7f7f7f7f) + (((b) >> 1) & 0x7f7f7f7f) + ((a) & (b) & 0x01010101))

/* this makes a row of the window at 1.5x from rows r0 and r1 of the
   image (the same row, or two whose mean it is): of each three
   pixels the first and last are the image's, the middle their mean.
   Unrolled 2->3 with zero integer divisions: */
static void
_tme_plan9_row_3_2(const tme_uint32_t *r0, const tme_uint32_t *r1, tme_uint32_t *to, unsigned int w)
{
  unsigned int x = 0, i = 0;

  if (r0 == r1) {
    for (; x + 3 <= w; x += 3, i += 2) {
      tme_uint32_t p0 = r0[i];
      tme_uint32_t p1 = r0[i + 1];
      to[x] = p0;
      to[x + 1] = _TME_PLAN9_MEAN(p0, p1);
      to[x + 2] = p1;
    }
    if (x < w) {
      tme_uint32_t p0 = r0[i];
      to[x++] = p0;
      if (x < w) to[x++] = _TME_PLAN9_MEAN(p0, r0[i + 1]);
    }
    return;
  }

  for (; x + 3 <= w; x += 3, i += 2) {
    tme_uint32_t a0 = r0[i], a1 = r0[i + 1];
    tme_uint32_t b0 = r1[i], b1 = r1[i + 1];
    tme_uint32_t m0 = _TME_PLAN9_MEAN(a0, b0);
    tme_uint32_t m1 = _TME_PLAN9_MEAN(a1, b1);
    to[x] = m0;
    to[x + 1] = _TME_PLAN9_MEAN(_TME_PLAN9_MEAN(a0, a1), _TME_PLAN9_MEAN(b0, b1));
    to[x + 2] = m1;
  }
  if (x < w) {
    tme_uint32_t a0 = r0[i], b0 = r1[i];
    to[x++] = _TME_PLAN9_MEAN(a0, b0);
    if (x < w) {
      tme_uint32_t a1 = r0[i + 1], b1 = r1[i + 1];
      to[x++] = _TME_PLAN9_MEAN(_TME_PLAN9_MEAN(a0, a1), _TME_PLAN9_MEAN(b0, b1));
    }
  }
}

/* this sends rectangle [x0, x1) x [y0, y1) of the image as shown to the window.
   at 2x and 1.5x the image is NME's 1x one, made larger here: */
static void
_tme_plan9_draw_rect(struct tme_plan9_display *display, struct tme_plan9_screen *screen,
		     int sx0, int sx1, int y0, int y1, int do_flush)
{
  unsigned int w, row_bytes, rows, chunk, need, n, x, zoom;
  int y, h, ww, wh, dx0, dx1, max_dw;
  tme_uint8_t *p;
  const tme_uint32_t *from;
  tme_uint32_t *to;

  /* zoom is in halves (2=1x, 3=1.5x, 4=2x): */
  zoom = (display->fb_scale == TME_FB_XLAT_SCALE_NONE
	  && (display->scale_now == TME_FB_XLAT_SCALE_DOUBLE
	      || display->scale_now == TME_PLAN9_FB_SCALE_3_2)) ? display->scale_now : 2;
  ww = display->win_maxx - display->win_minx;
  wh = display->win_maxy - display->win_miny;
  max_dw = (int) ((screen->image_width * zoom) / 2);
  if (max_dw > ww - display->dst_x) max_dw = ww - display->dst_x;
  if (sx0 < 0) sx0 = 0;
  if (sx1 > (int) screen->image_width) sx1 = (int) screen->image_width;
  /* Align source span to even pixel boundaries so 2x and 1.5x (2->3) match cleanly: */
  sx0 &= ~1;
  sx1 = (sx1 + 1) & ~1;
  if (sx1 > (int) screen->image_width) sx1 = (int) screen->image_width;
  dx0 = (sx0 * (int) zoom) / 2;
  dx1 = (sx1 * (int) zoom) / 2;
  if (dx1 > max_dw) dx1 = max_dw;
  if (y1 > (int) ((screen->image_height * zoom) / 2)) y1 = (screen->image_height * zoom) / 2;
  if (y1 > wh - display->dst_y) y1 = wh - display->dst_y;
  if (dx1 <= dx0 || y1 <= y0) {
    return;
  }
  w = (unsigned int) (dx1 - dx0);
  row_bytes = w * 4;
  rows = P9_DRAW_CHUNK / row_bytes;
  if (rows < 1) rows = 1;
  need = 21 + rows * row_bytes + 46;
  if (need > display->draw_buf_size) {
    display->draw_buf = tme_renew(tme_uint8_t, display->draw_buf, need);
    display->draw_buf_size = need;
  }
  for (y = y0; y < y1; y += chunk) {
    chunk = TME_MIN(rows, (unsigned int) (y1 - y));
    h = chunk;
    p = display->draw_buf;

    /* load the rows into image 2 where they will go, then draw them: */
    p[0] = 'y';
    _tme_plan9_put32(p + 1, 2);
    _tme_plan9_put32(p + 5, display->dst_x + dx0);
    _tme_plan9_put32(p + 9, display->dst_y + y);
    _tme_plan9_put32(p + 13, display->dst_x + dx1);
    _tme_plan9_put32(p + 17, display->dst_y + y + h);
    for (n = 0; n < chunk; n++) {
      if (zoom == 2) {
	memcpy(p + 21 + n * row_bytes,
	       screen->image + ((unsigned long) (y + n) * screen->image_width + (unsigned long) sx0) * 4,
	       row_bytes);
	continue;
      }
      to = (tme_uint32_t *) (p + 21 + n * row_bytes);
      if (zoom == 3) {
	unsigned int sy = (unsigned int) (y + n);
	unsigned int sr = (sy / 3) * 2 + (sy % 3 == 2);
	from = (const tme_uint32_t *) (screen->image + ((unsigned long) sr * screen->image_width + (unsigned long) sx0) * 4);
	_tme_plan9_row_3_2(from, from + (sy % 3 == 1 ? screen->image_width : 0), to, w);
	continue;
      }
      /* 2x zoom: duplicate previous output row on odd rows when already built in chunk: */
      if (n > 0 && (((y + n) & 1) != 0)) {
	memcpy(to, p + 21 + (n - 1) * row_bytes, row_bytes);
	continue;
      }
      from = (const tme_uint32_t *) (screen->image + ((unsigned long) ((y + n) >> 1) * screen->image_width + (unsigned long) sx0) * 4);
      for (x = 0; x + 1 < w; x += 2) {
	tme_uint32_t v = from[x >> 1];
	to[x] = v;
	to[x + 1] = v;
      }
      if (x < w) {
	to[x] = from[x >> 1];
      }
    }
    p += 21 + chunk * row_bytes;
    p += _tme_plan9_draw_d(display, p, 2,
			   display->dst_x + dx0, display->dst_y + y,
			   display->dst_x + dx1, display->dst_y + y + h,
			   display->dst_x + dx0, display->dst_y + y);
    if (do_flush && y + h >= y1) {
      *p++ = 'v';
    }
    n = p - display->draw_buf;
    if (p9_write(display->draw_data, display->draw_buf, n) != (int) n) {
      _tme_plan9_draw_close(display);
      return;
    }
  }
  display->draws++;
}

static void
_tme_plan9_draw_rows(struct tme_plan9_display *display, struct tme_plan9_screen *screen, int y0, int y1)
{
  _tme_plan9_draw_rect(display, screen, 0, (int) screen->image_width, y0, y1, TRUE);
}

/* this picks the frame buffer scale for the window: */
static int
_tme_plan9_scale_for(struct tme_plan9_display *display, struct tme_plan9_screen *screen)
{
  const struct tme_fb_connection *conn_fb_other;
  int fw, fh, ww, wh;

  conn_fb_other = (const struct tme_fb_connection *) screen->screen.tme_screen_fb->tme_fb_connection.tme_connection_other;
  fw = conn_fb_other->tme_fb_connection_width;
  fh = conn_fb_other->tme_fb_connection_height;
  ww = display->win_maxx - display->win_minx;
  wh = display->win_maxy - display->win_miny;
  switch (display->scale_mode) {
  case TME_PLAN9_SCALE_1X: return (TME_FB_XLAT_SCALE_NONE);
  case TME_PLAN9_SCALE_2X: return (TME_FB_XLAT_SCALE_DOUBLE);
  case TME_PLAN9_SCALE_HALF: return (TME_FB_XLAT_SCALE_HALF);
  case TME_PLAN9_SCALE_3_2: return (TME_PLAN9_FB_SCALE_3_2);
  default: break;
  }
  if (!display->attached || display->hidden) {
    return (display->hidpi ? TME_FB_XLAT_SCALE_DOUBLE : TME_FB_XLAT_SCALE_NONE);
  }
  if (display->hidpi && ww >= 2 * fw && wh >= 2 * fh) {
    return (TME_FB_XLAT_SCALE_DOUBLE);
  }
  /* a dense desk whose window cannot hold 2x: 1.5x rather than the
     frame buffer at half its size: */
  if (display->hidpi && 2 * ww >= 3 * fw && 2 * wh >= 3 * fh) {
    return (TME_PLAN9_FB_SCALE_3_2);
  }
  if (ww >= fw && wh >= fh) {
    return (TME_FB_XLAT_SCALE_NONE);
  }
  return (TME_FB_XLAT_SCALE_HALF);
}

/* this centres the image in the window: */
static void
_tme_plan9_place(struct tme_plan9_display *display, struct tme_plan9_screen *screen)
{
  const struct tme_fb_connection *conn_fb_other;
  int iw, ih;

  conn_fb_other = (const struct tme_fb_connection *) screen->screen.tme_screen_fb->tme_fb_connection.tme_connection_other;
  iw = (conn_fb_other->tme_fb_connection_width * display->scale_now) / TME_FB_XLAT_SCALE_NONE;
  ih = (conn_fb_other->tme_fb_connection_height * display->scale_now) / TME_FB_XLAT_SCALE_NONE;
  display->dst_x = TME_MAX(0, ((display->win_maxx - display->win_minx) - iw) / 2);
  display->dst_y = TME_MAX(0, ((display->win_maxy - display->win_miny) - ih) / 2);
  display->clear = TRUE;
  screen->redraw_all = TRUE;
}

/* the scale NME translates at: 2x and 1.5x are made here: */
static int
_tme_plan9_fb_scale(int scale)
{
  return (scale == TME_FB_XLAT_SCALE_DOUBLE || scale == TME_PLAN9_FB_SCALE_3_2 ? TME_FB_XLAT_SCALE_NONE : scale);
}

/* this is called when the window changes: */
static void
_tme_plan9_window_changed(struct tme_plan9_display *display)
{
  struct tme_plan9_screen *screen;
  int scale;

  _tme_plan9_draw_attach(display);
  screen = (struct tme_plan9_screen *) display->display.tme_display_screens;
  if (screen == NULL || screen->screen.tme_screen_fb == NULL
      || screen->screen.tme_screen_fb->tme_fb_connection.tme_connection_other == NULL) {
    return;
  }
  scale = _tme_plan9_scale_for(display, screen);
  display->scale_now = scale;
  scale = _tme_plan9_fb_scale(scale);
  if (scale != display->fb_scale) {
    display->fb_scale = scale;
    _tme_screen_scale_set(&screen->screen, scale);
  }
  _tme_plan9_place(display, screen);
}

/* the scale modes by name: */
const char *
_tme_plan9_scale_name(int mode)
{
  switch (mode) {
  case TME_PLAN9_SCALE_1X: return ("1x");
  case TME_PLAN9_SCALE_2X: return ("2x");
  case TME_PLAN9_SCALE_HALF: return ("half");
  case TME_PLAN9_SCALE_3_2: return ("1.5x");
  default: return ("auto");
  }
}

int
_tme_plan9_scale_parse(const char *name)
{
  if (!strcmp(name, "auto")) return (TME_PLAN9_SCALE_AUTO);
  if (!strcmp(name, "1x")) return (TME_PLAN9_SCALE_1X);
  if (!strcmp(name, "2x")) return (TME_PLAN9_SCALE_2X);
  if (!strcmp(name, "half")) return (TME_PLAN9_SCALE_HALF);
  if (!strcmp(name, "1.5x")) return (TME_PLAN9_SCALE_3_2);
  return (-1);
}

/* this sets the scale mode: */
void
_tme_plan9_display_scale_mode(struct tme_plan9_display *display, int mode)
{
  display->scale_mode = mode;
  _tme_plan9_window_changed(display);
}

/* the input pumps: */
static int
_tme_plan9_pump(const char *dev, int fd_out)
{
  char *argv[2];
  int pid, fd;

  /* the device is opened here, before the window is attached, so that
     a reshape after that is not missed: */
  fd = p9_open(dev, P9_OREAD);
  if (fd < 0) {
    return (-1);
  }
  pid = p9_rfork(P9_RFPROC | P9_RFFDG | P9_RFNOWAIT);
  if (pid == 0) {
    p9_dup(fd, 0);
    p9_dup(fd_out, 1);
    /* cat keeps none of nmesh's other files (the 9P server's pipe
       among them, which must close when nmesh exits): */
    for (fd = 3; fd < 64; fd++) {
      p9_close(fd);
    }
    argv[0] = "cat";
    argv[1] = NULL;
    p9_exec("/bin/cat", argv);
    p9_exits("exec cat");
  }
  p9_close(fd);
  return (pid);
}

static void
_tme_plan9_input_start(struct tme_plan9_display *display)
{
  int p[2];

  if (p9_pipe(p) < 0) {
    return;
  }
  display->kbd_pid = _tme_plan9_pump("/dev/kbd", p[1]);
  display->mouse_pid = _tme_plan9_pump("/dev/mouse", p[1]);
  p9_close(p[1]);
  display->input_fd = p[0];
}

/* this returns the bytes waiting in a pipe: */
static unsigned long
_tme_plan9_queued(int fd)
{
  tme_uint8_t st[512];
  P9Dir dir;
  int n;

  n = p9_fstat(fd, st, sizeof(st));
  if (n <= 0 || !p9_decode_dir(st, n, &dir)) {
    return (0);
  }
  return (dir.length);
}

static int
_tme_plan9_utf8(const tme_uint8_t *s, int len, tme_uint32_t *rune)
{
  if (len <= 0) return (0);
  if (s[0] < 0x80) { *rune = s[0]; return (1); }
  if ((s[0] & 0xE0) == 0xC0 && len >= 2) { *rune = ((s[0] & 0x1F) << 6) | (s[1] & 0x3F); return (2); }
  if ((s[0] & 0xF0) == 0xE0 && len >= 3) { *rune = ((s[0] & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); return (3); }
  if ((s[0] & 0xF8) == 0xF0 && len >= 4) { *rune = ((s[0] & 0x07) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F); return (4); }
  *rune = s[0];
  return (1);
}

/* the modifier bits given with each key event, indexed by NME's
   keyboard modifiers (shift, lock, control, mod1 ... mod5), as the
   SDL host gives SDL's.  NME's host keyboard map attaches Shift_L to
   shift and Control_L to control; Plan 9's Alt and Mod4 keys are
   given as Meta_L and Meta_R (the Sun keyboard's diamond keys), which
   that map attaches to no modifier: */
#define TME_PLAN9_MOD_SHIFT	(1 << 0)
#define TME_PLAN9_MOD_CONTROL	(1 << 2)
static int _tme_plan9_keymods[TME_KEYBOARD_MODIFIER_MAX] = {
  TME_PLAN9_MOD_SHIFT, 0, TME_PLAN9_MOD_CONTROL, 0, 0, 0, 0, 0
};

/* the modifier bit of a key: */
static int
_tme_plan9_mod(tme_uint32_t rune)
{
  switch (rune) {
  case P9_KSHIFT: return (TME_PLAN9_MOD_SHIFT);
  case P9_KCTL: return (TME_PLAN9_MOD_CONTROL);
  default: return (0);
  }
}

/* a key's keysym: a letter is its key's, whatever the case (the case
   comes from the shift key), as the SDL host gives SDL's keycodes: */
static tme_keyboard_keyval_t
_tme_plan9_key_keysym(tme_uint32_t rune)
{
  if (rune >= 'A' && rune <= 'Z') {
    rune += 'a' - 'A';
  }
  return (_tme_plan9_rune_keysym(rune));
}

/* the time in milliseconds: */
static unsigned long
_tme_plan9_ms(void)
{
  struct timeval now;

  gettimeofday(&now, NULL);
  return ((unsigned long) now.tv_sec * 1000 + now.tv_usec / 1000);
}

/* the time in milliseconds by NME's clock, which stamps the key
   events (it is the time at the main loop's last turn): */
static unsigned long
_tme_plan9_key_ms(void)
{
  return ((unsigned long) TME_TIME_GET_MSEC(tme_thread_get_time()));
}

/* a key press or release.  NME wants the modifiers as they were just
   before the event.

   NME's Sun keyboard passes a key's release on only when 80 ms have
   gone by, by the times of its events, with no press of that key
   (generic/keyboard.c's filter of a host's autorepeat).  A key that
   comes sooner after shift or control was let go would be typed with
   the modifier still down, and so would all the keys taken in the
   same turn after the host ran this program late (they have one
   time).  So the release of a modifier is noted here, and what comes
   after it waits until NME's clock is past it: */
static void
_tme_plan9_key(struct tme_plan9_display *display, int down, tme_uint32_t rune, int *mods)
{
  tme_keyboard_keyval_t keysym;

  keysym = _tme_plan9_key_keysym(rune);
  if (keysym == TME_PLAN9_NO_KEYSYM) {
    return;
  }
  _tme_keyboard_key_event((down ? 1 : 0) | (*mods << 1), keysym, &display->display);
  if (down) {
    *mods |= _tme_plan9_mod(rune);
  }
  else {
    *mods &= ~_tme_plan9_mod(rune);
    if (_tme_plan9_mod(rune) != 0) {
      display->chars_mod = rune;
      display->chars_ready_ms = _tme_plan9_key_ms() + 100;
    }
  }
}

/* this types the characters waiting, each inside shift or control as
   it needs.  a character that needs the modifier last let go to be
   up waits until NME has passed that release on: */
static void
_tme_plan9_chars(struct tme_plan9_display *display)
{
  tme_uint32_t rune, mod;
  int mods;

  while (display->chars_len > 0 && display->keys_down_count == 0) {
    rune = display->chars[display->chars_head];
    mod = 0;
    if ((rune >= 'A' && rune <= 'Z') || (rune != 0 && rune < 0x7f && strchr("~!@#$%^&*()_+{}|:\"<>?", (int) rune) != NULL)) {
      mod = P9_KSHIFT;
    }
    else if (rune < 0x20 && rune != '\b' && rune != '\t' && rune != '\n' && rune != '\r' && rune != 0x1b) {
      mod = P9_KCTL;
    }
    if (display->chars_mod != 0 && mod != display->chars_mod
	&& _tme_plan9_key_ms() < display->chars_ready_ms) {
      break;
    }
    display->chars_head = (display->chars_head + 1) % TME_ARRAY_ELS(display->chars);
    display->chars_len--;
    mods = 0;
    if (mod != 0) _tme_plan9_key(display, TRUE, mod, &mods);
    _tme_plan9_key(display, TRUE, rune, &mods);
    _tme_plan9_key(display, FALSE, rune, &mods);
    if (mod != 0) _tme_plan9_key(display, FALSE, mod, &mods);
    else display->chars_mod = 0;
  }
}

/* a /dev/kbd message: 'k' (the keys down), 'K' (the keys still
   down after a release) or 'c' (a character typed): */
static void
_tme_plan9_kbd(struct tme_plan9_display *display, const tme_uint8_t *msg, int len)
{
  tme_uint32_t down[32], rune;
  unsigned int count, i, j;
  int step, mods;

  /* the modifiers held now: */
  mods = 0;
  for (i = 0; i < display->keys_down_count; i++) {
    mods |= _tme_plan9_mod(display->keys_down[i]);
  }

  /* a character with no key down (typed into the window by a program,
     or composed): press and release its key, inside shift or control
     as its character needs: */
  if (msg[0] == 'c') {
    if (display->keys_down_count == 0 && _tme_plan9_utf8(msg + 1, len - 1, &rune) > 0
	&& display->chars_len < TME_ARRAY_ELS(display->chars)) {
      display->chars[(display->chars_head + display->chars_len) % TME_ARRAY_ELS(display->chars)] = rune;
      display->chars_len++;
      _tme_plan9_chars(display);
    }
    return;
  }
  if (msg[0] != 'k' && msg[0] != 'K') {
    return;
  }
  count = 0;
  for (i = 1; i < (unsigned int) len && count < TME_ARRAY_ELS(down); i += step) {
    step = _tme_plan9_utf8(msg + i, len - i, &rune);
    if (step <= 0) break;
    down[count++] = rune;
  }

  /* release the keys no longer down, then press the new ones (a key
     is the same key whatever the case of its letter): */
  for (i = 0; i < display->keys_down_count; i++) {
    for (j = 0; j < count && _tme_plan9_key_keysym(down[j]) != _tme_plan9_key_keysym(display->keys_down[i]); j++);
    if (j == count) {
      _tme_plan9_key(display, FALSE, display->keys_down[i], &mods);
    }
  }
  for (j = 0; j < count; j++) {
    for (i = 0; i < display->keys_down_count && _tme_plan9_key_keysym(display->keys_down[i]) != _tme_plan9_key_keysym(down[j]); i++);
    if (i == display->keys_down_count) {
      _tme_plan9_key(display, TRUE, down[j], &mods);
    }
  }
  memcpy(display->keys_down, down, count * sizeof(down[0]));
  display->keys_down_count = count;
}

/* a /dev/mouse message: the pointer in the desk's coordinates.  the
   Sun's mouse only moves the guest's pointer by so much, and the guest
   stops its pointer at the edges of the frame buffer.  so that the
   guest's pointer stays under the desk's, this keeps where the guest's
   pointer is (in the frame buffer) and sends each move from there.
   (The guest must take the moves as they are: SunOS 4.1.1's window
   system, from which NeWS takes its pointer, doubles motion while the
   mouse moves unless its ws_scaling says a factor of 1, as the
   kernels of the disks in use here do.)

   The guest's pointer can still be somewhere else: when NeWS starts,
   and when a program in the guest moves it (a pie menu near an edge
   does).  So when the pointer comes into the window (its first
   message, or one after two seconds without any that is not next to
   the last: at rest in the window the next one is), with no button
   down, it is first sent into the top left corner, where the guest's
   pointer is too, wherever it was.  The move out of the corner waits
   until the guest's pointer has got there (the frame buffer's corner
   has changed, and then stayed the same for a while), or a second
   and a half: SunOS adds up the moves it has not given NeWS yet, and
   NeWS stops the pointer at the edges only after that.  When the
   corner did not change (and the guest's pointer was not there
   already), the guest's pointer did not get there, and it is sent into
   the corner again at once, up to seven times more, a button still
   waiting: SunOS 4.1.4's OpenWindows takes nothing from the mouse for
   its first 230 bytes or so (about 46 packets, however long it waited
   for them; the bytes are read from the serial chip), which left its
   pointer away from the desk's, and the first click somewhere else.
   A move into the corner is 55 bytes: */
#define TME_PLAN9_MOUSE_REST_MS	(2000)
#define TME_PLAN9_MOUSE_SYNC_MS	(1500)
#define TME_PLAN9_MOUSE_STILL_MS	(200)
#define TME_PLAN9_MOUSE_NEAR	(32)
#define TME_PLAN9_MOUSE_TRIES	(8)

/* a copy of the frame buffer's top left corner, 32 pixels square, of
   a frame buffer of one bit (the bwtwo) or eight bits (the cgthree) a
   pixel: */
static int
_tme_plan9_fb_corner(struct tme_plan9_display *display, tme_uint8_t *corner)
{
  const struct tme_fb_connection *fb;
  struct tme_screen *screen;
  unsigned long bypl, row;
  int y;

  screen = display->display.tme_display_screens;
  if (screen == NULL || screen->tme_screen_fb == NULL
      || (fb = (const struct tme_fb_connection *) screen->tme_screen_fb->tme_fb_connection.tme_connection_other) == NULL
      || fb->tme_fb_connection_buffer == NULL
      || (fb->tme_fb_connection_bits_per_pixel != 1
	  && fb->tme_fb_connection_bits_per_pixel != 8)) {
    return (FALSE);
  }
  bypl = ((((fb->tme_fb_connection_skipx + fb->tme_fb_connection_width) * fb->tme_fb_connection_bits_per_pixel)
	   + (fb->tme_fb_connection_scanline_pad - 1))
	  & -fb->tme_fb_connection_scanline_pad) / 8;
  row = (32 * fb->tme_fb_connection_bits_per_pixel) / 8;
  memset(corner, 0, sizeof(display->mouse_corner));
  for (y = 0; y < 32; y++) {
    memcpy(corner + y * row, fb->tme_fb_connection_buffer + y * bypl, row);
  }
  return (TRUE);
}

/* the frame buffer's size: */
static void
_tme_plan9_fb_size(struct tme_plan9_display *display, int *fw, int *fh)
{
  const struct tme_fb_connection *fb;
  struct tme_screen *screen;

  *fw = *fh = 0;
  screen = display->display.tme_display_screens;
  if (screen != NULL && screen->tme_screen_fb != NULL
      && (fb = (const struct tme_fb_connection *) screen->tme_screen_fb->tme_fb_connection.tme_connection_other) != NULL) {
    *fw = fb->tme_fb_connection_width;
    *fh = fb->tme_fb_connection_height;
  }
}

/* a move by dx, dy (in the mouse's units) or a button, and where the
   guest's pointer goes with it: */
static void
_tme_plan9_mouse_send(struct tme_plan9_display *display, int button, int dx, int dy)
{
  int fw, fh;

  /* NME's mouse code takes positions and sends the moves between
     them: */
  _tme_mouse_event(button,
		   display->display.tme_screen_mouse_warp_x + dx,
		   display->display.tme_screen_mouse_warp_y + dy,
		   &display->display);
  if (dx == 0 && dy == 0) {
    return;
  }
  _tme_plan9_fb_size(display, &fw, &fh);
  if (fw > 0) {
    display->ptr_x = TME_MAX(0, TME_MIN(display->ptr_x + dx, fw - 1));
    display->ptr_y = TME_MAX(0, TME_MIN(display->ptr_y + dy, fh - 1));
  }
}

/* this moves the guest's pointer to the desk's: */
static void
_tme_plan9_mouse_move(struct tme_plan9_display *display)
{
  int dx, dy;

  dx = display->ptr_want_x - display->ptr_x;
  dy = display->ptr_want_y - display->ptr_y;
  if (dx != 0 || dy != 0) {
    _tme_plan9_mouse_send(display, 0, dx, dy);
  }
}

/* this sends the guest's pointer into the top left corner and starts
   waiting for it to get there, noting at the first try whether it was
   there already, as far as known (at a try again it is believed to be
   there, sent; before the first move nothing is known): */
static void
_tme_plan9_mouse_align(struct tme_plan9_display *display, unsigned long ms)
{
  int fw, fh;

  _tme_plan9_fb_size(display, &fw, &fh);
  if (display->mouse_tries == 0) {
    display->mouse_from_corner = (display->mouse_last_ms != 0
				  && display->ptr_x < TME_PLAN9_MOUSE_NEAR
				  && display->ptr_y < TME_PLAN9_MOUSE_NEAR);
  }
  _tme_plan9_mouse_send(display, 0, -fw, -fh);
  display->mouse_sync_ms = ms;
  display->mouse_corner_moved = FALSE;
  _tme_plan9_fb_corner(display, display->mouse_corner);
}

/* this sends the changes of the buttons from what the guest has to
   buttons: */
static void
_tme_plan9_mouse_buttons(struct tme_plan9_display *display, int buttons)
{
  int bit, changed;

  changed = buttons ^ display->mouse_sent;
  for (bit = 0; bit < 3; bit++) {
    if (changed & (1 << bit)) {
      _tme_plan9_mouse_send(display, (buttons & (1 << bit)) ? (bit + 1) : -(bit + 1), 0, 0);
    }
  }
  display->mouse_sent = buttons & 7;
}

/* this is called at each update: the move out of the corner when its
   time has come, then the buttons' changes that waited for it, each
   where it came, then the move to where the desk's pointer is now: */
static void
_tme_plan9_mouse_sync(struct tme_plan9_display *display)
{
  tme_uint8_t corner[sizeof(display->mouse_corner)];
  unsigned long ms;
  int want_x, want_y;
  unsigned int i;

  if (display->mouse_sync_ms != 0) {
    ms = _tme_plan9_ms();
    if (_tme_plan9_fb_corner(display, corner)
	&& memcmp(corner, display->mouse_corner, sizeof(corner)) != 0) {
      memcpy(display->mouse_corner, corner, sizeof(corner));
      display->mouse_corner_moved = TRUE;
      display->mouse_corner_ms = ms;
    }
    else if (display->mouse_corner_moved
	     && ms - display->mouse_corner_ms >= TME_PLAN9_MOUSE_STILL_MS) {
      display->mouse_sync_ms = 0;
      display->mouse_tries = 0;
    }
    else if (ms - display->mouse_sync_ms >= TME_PLAN9_MOUSE_SYNC_MS) {
      if (!display->mouse_corner_moved && !display->mouse_from_corner
	  && ++display->mouse_tries < TME_PLAN9_MOUSE_TRIES) {
	_tme_plan9_mouse_align(display, ms);
      }
      else {
	display->mouse_sync_ms = 0;
      }
    }
  }
  if (display->mouse_sync_ms == 0) {
    want_x = display->ptr_want_x;
    want_y = display->ptr_want_y;
    for (i = 0; i < display->mouse_held_count; i++) {
      display->ptr_want_x = display->mouse_held[i].x;
      display->ptr_want_y = display->mouse_held[i].y;
      _tme_plan9_mouse_move(display);
      _tme_plan9_mouse_buttons(display, display->mouse_held[i].buttons);
    }
    display->mouse_held_count = 0;
    display->ptr_want_x = want_x;
    display->ptr_want_y = want_y;
    _tme_plan9_mouse_move(display);
  }
}

/* how long the guest's colour map stays the same before its window
   system is taken to have the screen, in milliseconds: */
#define TME_PLAN9_WS_SETTLED_MS	(3000)

/* this notes a colour map the guest has loaded: */
static void
_tme_plan9_map_seen(struct tme_plan9_display *display, const tme_uint32_t *map, unsigned int count)
{
  unsigned int i, j, n;

  n = 0;
  for (i = 0; i < count && n <= 64; i++) {
    for (j = 0; j < i && map[j] != map[i]; j++);
    if (j == i) n++;
  }
  /* SunOS's text console's map (two colours or fewer) is the one that
     follows the PROM's (more); the frame buffer's first, all black,
     is not it: */
  if (n <= 2 && display->map_colours > 2) {
    display->map_console_seen = TRUE;
  }
  display->map_colours = n;
  display->map_changed_ms = _tme_plan9_ms();
}

/* whether the guest's window system has the screen, and so reads the
   mouse.  until then nothing is passed on to the guest's mouse: what
   was sent piled up in SunOS 4.1.4's mouse stream, nobody reading it,
   and when the stream was full SunOS printed "Mouse buffer flushed
   when overrun." on the console, again and again.  a print while
   OpenWindows' console window was taking the console (consdev
   redirected, consvp still null) faulted in printf, and printf again
   from the fault, until the kernel's stack ran out: the processor
   took a trap with traps disabled, the guest restarted and nmesh
   often crashed.  moving the pointer over the window while the guest
   booted did it, and our moves into the top left corner more so.
   the window system's having the screen is seen in the colour map:
   after the PROM's (nine colours on the SPARCstation 2) and SunOS's
   text console's (two), OpenWindows loads its own, and the mouse is
   passed on once they have stayed the same for 3 s.  a frame buffer
   without a colour map (the bwtwo) passes it on from the start: */
static int
_tme_plan9_guest_ws(struct tme_plan9_display *display, unsigned long ms)
{
  struct tme_plan9_screen *screen;
  const struct tme_fb_connection *conn_fb_other;

  if (display->guest_ws) {
    return (TRUE);
  }
  screen = (struct tme_plan9_screen *) display->display.tme_display_screens;
  if (screen == NULL || screen->screen.tme_screen_fb == NULL
      || (conn_fb_other = (const struct tme_fb_connection *)
	  screen->screen.tme_screen_fb->tme_fb_connection.tme_connection_other) == NULL) {
    return (FALSE);
  }
  if (conn_fb_other->tme_fb_connection_depth == 1
      || (display->map_console_seen
	  && display->map_colours > 2
	  && ms - display->map_changed_ms >= TME_PLAN9_WS_SETTLED_MS)) {
    display->guest_ws = TRUE;
  }
  return (display->guest_ws);
}

static void
_tme_plan9_mouse(struct tme_plan9_display *display, int x, int y, int buttons)
{
  unsigned long ms;
  int gx, gy, fw, fh, changed;

  gx = ((x - display->win_minx - display->dst_x) * TME_FB_XLAT_SCALE_NONE) / display->scale_now;
  gy = ((y - display->win_miny - display->dst_y) * TME_FB_XLAT_SCALE_NONE) / display->scale_now;
  _tme_plan9_fb_size(display, &fw, &fh);
  if (fw > 0) {
    gx = TME_MAX(0, TME_MIN(gx, fw - 1));
    gy = TME_MAX(0, TME_MIN(gy, fh - 1));
  }
  ms = _tme_plan9_ms();

  /* nothing is passed on before the guest's window system reads the
     mouse (see _tme_plan9_guest_ws); the first move after that is a
     first message, and sends the pointer into the corner: */
  if (!_tme_plan9_guest_ws(display, ms)) {
    display->mouse_buttons = buttons & 7;
    return;
  }
  changed = buttons ^ display->mouse_buttons;
  if (fw > 0 && buttons == 0 && display->mouse_buttons == 0
      && display->mouse_sync_ms == 0
      && (display->mouse_last_ms == 0
	  || (ms - display->mouse_last_ms > TME_PLAN9_MOUSE_REST_MS
	      && (abs(gx - display->ptr_want_x) > TME_PLAN9_MOUSE_NEAR
		  || abs(gy - display->ptr_want_y) > TME_PLAN9_MOUSE_NEAR)))) {
    display->mouse_tries = 0;
    _tme_plan9_mouse_align(display, ms);
  }
  display->mouse_last_ms = ms;
  display->ptr_want_x = gx;
  display->ptr_want_y = gy;

  /* while the move out of the corner waits, moves only change where
     it goes, and the buttons' changes wait for it, each with where it
     came.  (They were sent at once, and the move out with them, before
     the guest's pointer had got to the corner: SunOS added the two
     moves together, and a click right after the pointer came into the
     window landed somewhere else, its release sometimes on another
     window.) */
  if (display->mouse_sync_ms != 0) {
    if (changed && display->mouse_held_count < TME_ARRAY_ELS(display->mouse_held)) {
      display->mouse_held[display->mouse_held_count].buttons = buttons & 7;
      display->mouse_held[display->mouse_held_count].x = gx;
      display->mouse_held[display->mouse_held_count].y = gy;
      display->mouse_held_count++;
    }
    display->mouse_buttons = buttons & 7;
    return;
  }
  _tme_plan9_mouse_move(display);
  _tme_plan9_mouse_buttons(display, buttons);
  display->mouse_buttons = buttons & 7;
}

/* this takes what the pumps have read: */
static int
_tme_plan9_input(struct tme_plan9_display *display)
{
  unsigned long queued;
  unsigned int i, len;
  int n, resized, did;
  tme_uint8_t *b;

  if (display->input_fd < 0) {
    return (FALSE);
  }
  did = resized = FALSE;
  for (;;) {
    queued = _tme_plan9_queued(display->input_fd);
    n = sizeof(display->input_buf) - display->input_len;
    if (queued > 0 && n > 0) {
      if ((unsigned long) n > queued) n = queued;
      n = p9_read(display->input_fd, display->input_buf + display->input_len, n);
      if (n <= 0) {
	break;
      }
      display->input_len += n;
      did = TRUE;
    }

    /* nothing new, and nothing that waited: */
    else if (!display->input_held) {
      break;
    }
    display->input_held = FALSE;

    /* the records: 49 bytes of 'm' or 'r' from /dev/mouse, and
       NUL-terminated ones from /dev/kbd: */
    b = display->input_buf;
    for (i = 0; i < display->input_len; ) {
      if (b[i] == 'm' || b[i] == 'r') {
	if (display->input_len - i < 49) break;
	if (b[i] == 'r') {
	  resized = TRUE;
	}
	else {
	  char rec[50];
	  memcpy(rec, b + i, 49);
	  rec[49] = '\0';
	  display->mouse_x = atoi(rec + 1);
	  display->mouse_y = atoi(rec + 13);
	  _tme_plan9_mouse(display, display->mouse_x, display->mouse_y, atoi(rec + 25));
	}
	i += 49;
      }
      else if (b[i] == 'k' || b[i] == 'K' || b[i] == 'c') {
	for (len = i; len < display->input_len && b[len] != '\0'; len++);
	if (len == display->input_len) break;

	/* keys wait (and what was read after them) while NME holds a
	   modifier's release: */
	if (b[i] != 'c' && display->chars_mod != 0
	    && _tme_plan9_key_ms() < display->chars_ready_ms) {
	  display->input_held = TRUE;
	  break;
	}
	_tme_plan9_kbd(display, b + i, len - i);
	i = len + 1;
      }
      else {
	i++;
      }
    }
    memmove(b, b + i, display->input_len - i);
    display->input_len -= i;
    if (display->input_held) {
      break;
    }
    if (display->input_len == sizeof(display->input_buf)) {
      display->input_len = 0;
    }
  }
  if (resized) {
    _tme_plan9_window_changed(display);
  }
  return (did);
}

/* whether the window's image is no longer where it was attached: */
static int
_tme_plan9_window_moved(struct tme_plan9_display *display)
{
  char info[160];
  tme_uint8_t n[140];
  int len, minx, miny, maxx, maxy;

  /* name the window's image again, as image 9, and free that: */
  len = strlen(display->winname);
  n[0] = 'n';
  _tme_plan9_put32(n + 1, 9);
  n[5] = len;
  memcpy(n + 6, display->winname, len);
  if (p9_write(display->draw_data, n, 6 + len) <= 0) {
    return (TRUE);
  }
  len = p9_read(display->draw_ctl, info, sizeof(info) - 1);
  n[0] = 'f';
  _tme_plan9_put32(n + 1, 9);
  p9_write(display->draw_data, n, 5);
  if (!_tme_plan9_draw_info(info, len, NULL, &minx, &miny, &maxx, &maxy)) {
    return (TRUE);
  }
  if (!display->hidden && strncmp(display->winname, "noborder", 8)) {
    minx += P9_BORDER; miny += P9_BORDER;
    maxx -= P9_BORDER; maxy -= P9_BORDER;
  }
  return (minx != display->win_minx || miny != display->win_miny
	  || maxx != display->win_maxx || maxy != display->win_maxy);
}

static void _tme_plan9_screen_redraw _TME_P((struct tme_screen *, int, int, int, int));

/* the display's update, before the screens are translated: */
static bool
_tme_plan9_display_update(struct tme_display *_display)
{
  struct tme_plan9_display *display;
  struct tme_plan9_screen *screen;
  char name[128];

  display = (struct tme_plan9_display *) _display;
  display->frames++;
  if (!display->attached && (display->frames % 60) == 1) {
    _tme_plan9_window_changed(display);
  }

  /* a window that is moved or reshaped gets a new image, and its
     /dev/mouse says 'r'.  as the Mac port does, look at /dev/winname
     now and then too, and at where the window is, in case that was
     missed (it is, when the window manager places the window before
     the input pumps start): */
  else if (display->has_winname && (display->frames % 120) == 0
	   && (!_tme_plan9_winname(name, sizeof(name))
	       || strcmp(name, display->winname) != 0
	       || _tme_plan9_window_moved(display))) {
    _tme_plan9_window_changed(display);
  }
  if (_tme_plan9_input(display)) {
    tme_nme_note_activity();
  }
  _tme_plan9_chars(display);
  _tme_plan9_mouse_sync(display);
  if (display->fs != NULL) {
    if (!tme_nme_is_deep_idle() || (display->frames & 1) == 0) {
      if (_tme_plan9_fs_poll(display->fs)) {
        tme_nme_note_activity();
      }
    }

    /* while the machine is paused, nothing but this runs: */
    while (display->paused) {
      _tme_plan9_fs_wait(display->fs, 20);
      _tme_plan9_input(display);
    }
  }

  /* a window that was attached anew, placed or scaled is drawn now:
     NME asks for a redraw only when the guest's frame buffer has
     changed, and an idle guest's does not (the window stayed empty
     after a reshape until the guest drew something).  a new image
     (another translation scale) waits for NME's translation, which
     asks for the redraw itself: */
  screen = (struct tme_plan9_screen *) display->display.tme_display_screens;
  if (screen != NULL && (display->clear || screen->redraw_all)
      && !screen->untranslated
      && screen->screen.tme_screen_fb != NULL
      && screen->screen.tme_screen_fb->tme_fb_connection.tme_connection_other != NULL) {
    tme_mutex_lock(&display->display.tme_display_mutex);
    _tme_plan9_screen_redraw(&screen->screen, 0, 0, 0, 0);
    tme_mutex_unlock(&display->display.tme_display_mutex);
  }
  return (TRUE);
}

/* the display's init: */
static bool
_tme_plan9_display_init(struct tme_display *_display)
{
  struct tme_plan9_display *display;

  display = (struct tme_plan9_display *) _display;
  _tme_plan9_input_start(display);
  if (_tme_plan9_draw_attach(display)) {
    display->display.tme_screen_width = display->win_maxx - display->win_minx;
    display->display.tme_screen_height = display->win_maxy - display->win_miny;
  }
  return (TRUE);
}

/* a new screen: */
static void
_tme_plan9_screen_init(struct tme_screen *_screen)
{
  struct tme_plan9_screen *screen;
  struct tme_plan9_display *display;

  screen = (struct tme_plan9_screen *) _screen;
  display = (struct tme_plan9_display *) screen->screen.tme_screen_display;
  display->scale_now = _tme_plan9_scale_for(display, screen);
  display->fb_scale = _tme_plan9_fb_scale(display->scale_now);
  screen->screen.tme_screen_fb_scale = display->fb_scale;
}

/* this gives the frame buffer translation its image: */
static void
_tme_plan9_screen_resize(struct tme_screen *_screen)
{
  struct tme_plan9_screen *screen;
  struct tme_plan9_display *display;
  struct tme_fb_connection *conn_fb;
  const struct tme_fb_connection *conn_fb_other;
  unsigned long size;

  screen = (struct tme_plan9_screen *) _screen;
  display = (struct tme_plan9_display *) screen->screen.tme_screen_display;
  conn_fb = screen->screen.tme_screen_fb;
  conn_fb_other = (const struct tme_fb_connection *) conn_fb->tme_fb_connection.tme_connection_other;

  screen->image_width = conn_fb->tme_fb_connection_width;
  screen->image_height = (conn_fb_other->tme_fb_connection_height * display->fb_scale) / TME_FB_XLAT_SCALE_NONE;
  tme_free(screen->image);
  screen->image = tme_new0(tme_uint8_t, (unsigned long) conn_fb->tme_fb_connection_width * conn_fb->tme_fb_connection_height * 4);
  screen->untranslated = TRUE;

  conn_fb->tme_fb_connection_buffer = screen->image;
  conn_fb->tme_fb_connection_buffsz = conn_fb->tme_fb_connection_width * conn_fb->tme_fb_connection_height * 4;
  conn_fb->tme_fb_connection_skipx = 0;
  conn_fb->tme_fb_connection_scanline_pad = 32;
  conn_fb->tme_fb_connection_order = TME_ENDIAN_LITTLE;
  conn_fb->tme_fb_connection_bits_per_pixel = 32;
  conn_fb->tme_fb_connection_depth = 24;
  conn_fb->tme_fb_connection_class = TME_FB_XLAT_CLASS_COLOR;
  conn_fb->tme_fb_connection_mask_r = 0xff0000;
  conn_fb->tme_fb_connection_mask_g = 0x00ff00;
  conn_fb->tme_fb_connection_mask_b = 0x0000ff;

  /* the copy of the emulated frame buffer, to find what changed: */
  size = (unsigned long) conn_fb_other->tme_fb_connection_height
    * ((((conn_fb_other->tme_fb_connection_skipx + conn_fb_other->tme_fb_connection_width)
	 * conn_fb_other->tme_fb_connection_bits_per_pixel)
	+ (conn_fb_other->tme_fb_connection_scanline_pad - 1))
       / conn_fb_other->tme_fb_connection_scanline_pad)
    * (conn_fb_other->tme_fb_connection_scanline_pad / 8);
  tme_free(screen->shadow);
  screen->shadow = tme_new0(tme_uint8_t, size);
  screen->shadow_size = size;
  _tme_plan9_place(display, screen);
}

/* this sends what changed to the window: */
static void
_tme_plan9_screen_redraw(struct tme_screen *_screen, int x, int y, int w, int h)
{
  struct tme_plan9_screen *screen;
  struct tme_plan9_display *display;
  const struct tme_fb_connection *conn_fb_other;
  const struct tme_fb_connection *conn_fb;
  unsigned long row_bytes, rows, row, bypl;
  long run;
  const tme_uint8_t *src;
  int scale;

  screen = (struct tme_plan9_screen *) _screen;
  display = (struct tme_plan9_display *) screen->screen.tme_screen_display;
  screen->untranslated = FALSE;
  if (!display->attached || display->hidden || screen->image == NULL) {
    return;
  }
  if (display->clear) {
    _tme_plan9_draw_clear(display);
    screen->redraw_all = TRUE;
    if (!display->attached) {
      return;
    }
  }

  /* compare the emulated frame buffer as it was last translated (the
     copy NME keeps after it, in fb.c; the frame buffer itself may
     have changed since) with what was drawn, a row at a time, and
     send the image rows of each run that changed: */
  conn_fb_other = (const struct tme_fb_connection *) screen->screen.tme_screen_fb->tme_fb_connection.tme_connection_other;

  /* a new colour map (the cgthree's, when the guest loads it) makes
     NME translate every row again without any byte of the frame
     buffer changing, so every row is drawn: */
  conn_fb = screen->screen.tme_screen_fb;
  if (conn_fb->tme_fb_connection_map_pixel != NULL
      && (conn_fb->tme_fb_connection_map_pixel_count != screen->map_count
	  || memcmp(screen->map, conn_fb->tme_fb_connection_map_pixel,
		    conn_fb->tme_fb_connection_map_pixel_count * sizeof(tme_uint32_t)) != 0)) {
    tme_free(screen->map);
    screen->map_count = conn_fb->tme_fb_connection_map_pixel_count;
    screen->map = tme_new(tme_uint32_t, screen->map_count);
    memcpy(screen->map, conn_fb->tme_fb_connection_map_pixel, screen->map_count * sizeof(tme_uint32_t));
    screen->redraw_all = TRUE;
    _tme_plan9_map_seen(display, screen->map, screen->map_count);
  }

  src = conn_fb_other->tme_fb_connection_buffer;
  rows = conn_fb_other->tme_fb_connection_height;
  if (src != NULL) {
    bypl = ((((conn_fb_other->tme_fb_connection_skipx + conn_fb_other->tme_fb_connection_width)
	      * conn_fb_other->tme_fb_connection_bits_per_pixel)
	     + (conn_fb_other->tme_fb_connection_scanline_pad - 1))
	    & -conn_fb_other->tme_fb_connection_scanline_pad) / 8;
    src += ((((rows * bypl) + 3) & -4) + bypl * 2) & -4;
  }
  scale = display->scale_now;
  if (src == NULL || rows == 0 || screen->shadow_size < rows) {
    _tme_plan9_draw_rows(display, screen, 0, 2 * screen->image_height);
    return;
  }
  row_bytes = screen->shadow_size / rows;
  run = -1;
  {
    unsigned long bx0 = row_bytes, bx1 = 0;
    int did_draw = FALSE;
    unsigned int bpp = conn_fb_other->tme_fb_connection_bits_per_pixel;
    unsigned int fw = conn_fb_other->tme_fb_connection_width;
    for (row = 0; row <= rows; row++) {
      int dirty = FALSE;
      if (row < rows) {
	if (screen->redraw_all) {
	  dirty = TRUE;
	  bx0 = 0;
	  bx1 = row_bytes;
	} else {
	  const tme_uint8_t *sr = src + row * row_bytes;
	  const tme_uint8_t *sh = screen->shadow + row * row_bytes;
	  if (memcmp(sr, sh, row_bytes) != 0) {
	    unsigned long lo = 0, hi = row_bytes;
	    dirty = TRUE;
	    if (bpp == 1 || bpp == 8) {
	      while (lo < row_bytes && sr[lo] == sh[lo]) lo++;
	      while (hi > lo && sr[hi - 1] == sh[hi - 1]) hi--;
	      if (lo < bx0) bx0 = lo;
	      if (hi > bx1) bx1 = hi;
	    } else {
	      bx0 = 0;
	      bx1 = row_bytes;
	    }
	  }
	}
      }
      if (dirty) {
	if (run < 0) run = row;
	continue;
      }
      if (run >= 0) {
	int sx0 = 0, sx1 = (int) screen->image_width;
	memcpy(screen->shadow + run * row_bytes, src + run * row_bytes, (row - run) * row_bytes);
	if (bx0 < bx1 && (bpp == 1 || bpp == 8)) {
	  unsigned int px0 = (bpp == 1) ? (unsigned int)(bx0 * 8) : (unsigned int)bx0;
	  unsigned int px1 = (bpp == 1) ? (unsigned int)(bx1 * 8) : (unsigned int)bx1;
	  if (px1 > fw) px1 = fw;
	  sx0 = (int)(((unsigned long)px0 * display->fb_scale) / TME_FB_XLAT_SCALE_NONE);
	  sx1 = (int)(((unsigned long)px1 * display->fb_scale + TME_FB_XLAT_SCALE_NONE - 1) / TME_FB_XLAT_SCALE_NONE);
	}
	_tme_plan9_draw_rect(display, screen, sx0, sx1,
			     (run * scale) / TME_FB_XLAT_SCALE_NONE,
			     (row * scale + TME_FB_XLAT_SCALE_NONE - 1) / TME_FB_XLAT_SCALE_NONE,
			     FALSE);
	did_draw = TRUE;
	run = -1;
	bx0 = row_bytes;
	bx1 = 0;
      }
    }
    if (did_draw && display->attached) {
      tme_uint8_t flush_cmd = 'v';
      if (p9_write(display->draw_data, &flush_cmd, 1) != 1) {
	_tme_plan9_draw_close(display);
      }
    }
  }
  screen->redraw_all = FALSE;
}

/* the PNG of the screen, the emulated frame buffer's size, grey: */
static tme_uint32_t _tme_plan9_crc_table[256];

static tme_uint32_t
_tme_plan9_crc(const tme_uint8_t *p, unsigned long n, tme_uint32_t c)
{
  unsigned int k;

  if (_tme_plan9_crc_table[1] == 0) {
    for (k = 0; k < 256; k++) {
      tme_uint32_t v = k;
      int j;
      for (j = 0; j < 8; j++) v = (v & 1) ? (0xEDB88320 ^ (v >> 1)) : (v >> 1);
      _tme_plan9_crc_table[k] = v;
    }
  }
  c = ~c;
  while (n--) c = _tme_plan9_crc_table[(c ^ *p++) & 0xFF] ^ (c >> 8);
  return (~c);
}

static tme_uint8_t *
_tme_plan9_png_chunk(tme_uint8_t *p, const char *type, const tme_uint8_t *data, unsigned long n)
{
  tme_uint32_t crc;

  p[0] = n >> 24; p[1] = n >> 16; p[2] = n >> 8; p[3] = n;
  memcpy(p + 4, type, 4);
  if (n) memmove(p + 8, data, n);
  crc = _tme_plan9_crc(p + 4, n + 4, 0);
  p += 8 + n;
  p[0] = crc >> 24; p[1] = crc >> 16; p[2] = crc >> 8; p[3] = crc;
  return (p + 4);
}

int
_tme_plan9_screen_png(struct tme_plan9_display *display, tme_uint8_t **_png, unsigned long *_size)
{
  struct tme_plan9_screen *screen;
  const struct tme_fb_connection *conn_fb_other;
  unsigned int w, h, x, y, row, step;
  unsigned long raw_size, z_size, i, done;
  tme_uint8_t *raw, *z, *png, *p, *pix;
  tme_uint32_t a, b;
  static const tme_uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
  tme_uint8_t ihdr[13];

  screen = (struct tme_plan9_screen *) display->display.tme_display_screens;
  if (screen == NULL || screen->image == NULL) {
    return (ENOENT);
  }
  conn_fb_other = (const struct tme_fb_connection *) screen->screen.tme_screen_fb->tme_fb_connection.tme_connection_other;
  w = conn_fb_other->tme_fb_connection_width;
  h = conn_fb_other->tme_fb_connection_height;
  step = display->fb_scale;

  /* 8-bit grey rows, each after its filter byte, taken from the image: */
  row = w + 1;
  raw_size = (unsigned long) row * h;
  raw = tme_new(tme_uint8_t, raw_size);
  if (step == TME_FB_XLAT_SCALE_NONE && screen->image_width >= w && screen->image_height >= h) {
    for (y = 0; y < h; y++) {
      tme_uint8_t *dst_row = raw + (unsigned long) y * row;
      const tme_uint8_t *src_row = screen->image + (unsigned long) y * screen->image_width * 4;
      dst_row[0] = 0;
      for (x = 0; x < w; x++) {
        dst_row[1 + x] = (src_row[0] + 2 * src_row[1] + src_row[2]) >> 2;
        src_row += 4;
      }
    }
  } else {
    for (y = 0; y < h; y++) {
      unsigned long iy = ((unsigned long) y * step) / TME_FB_XLAT_SCALE_NONE;
      tme_uint8_t *dst_row = raw + (unsigned long) y * row;
      if (iy >= screen->image_height) iy = screen->image_height - 1;
      dst_row[0] = 0;
      for (x = 0; x < w; x++) {
        unsigned long ix = ((unsigned long) x * step) / TME_FB_XLAT_SCALE_NONE;
        if (ix >= screen->image_width) ix = screen->image_width - 1;
        pix = screen->image + (iy * screen->image_width + ix) * 4;
        dst_row[1 + x] = (pix[0] + 2 * pix[1] + pix[2]) >> 2;
      }
    }
  }

  /* zlib, in stored blocks: */
  z_size = 2 + raw_size + 5 * (raw_size / 65535 + 1) + 4;
  z = tme_new(tme_uint8_t, z_size);
  p = z;
  *p++ = 0x78; *p++ = 0x01;
  for (done = 0; done < raw_size; done += i) {
    i = TME_MIN(raw_size - done, 65535UL);
    *p++ = (done + i == raw_size);
    *p++ = i; *p++ = i >> 8; *p++ = ~i; *p++ = (~i) >> 8;
    memcpy(p, raw + done, i);
    p += i;
  }
  /* Deferred-modulo Adler32 (NMAX=5552) eliminates 99.98% of divisions: */
  a = 1; b = 0;
  for (done = 0; done < raw_size; ) {
    unsigned long chunk_n = TME_MIN(raw_size - done, 5552UL);
    const tme_uint8_t *rp = raw + done;
    done += chunk_n;
    while (chunk_n--) {
      a += *rp++;
      b += a;
    }
    a %= 65521;
    b %= 65521;
  }
  *p++ = b >> 8; *p++ = b; *p++ = a >> 8; *p++ = a;
  z_size = p - z;
  tme_free(raw);

  png = tme_new(tme_uint8_t, 8 + 25 + 12 + z_size + 12);
  memcpy(png, sig, 8);
  ihdr[0] = w >> 24; ihdr[1] = w >> 16; ihdr[2] = w >> 8; ihdr[3] = w;
  ihdr[4] = h >> 24; ihdr[5] = h >> 16; ihdr[6] = h >> 8; ihdr[7] = h;
  ihdr[8] = 8; ihdr[9] = 0; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
  p = _tme_plan9_png_chunk(png + 8, "IHDR", ihdr, 13);
  p = _tme_plan9_png_chunk(p, "IDAT", z, z_size);
  p = _tme_plan9_png_chunk(p, "IEND", NULL, 0);
  tme_free(z);
  *_png = png;
  *_size = p - png;
  return (TME_OK);
}

/* the new Plan 9 display function: */
NME_ELEMENT_SUB_NEW_DECL(host_plan9,display) {
  struct tme_plan9_display *display;
  const char *srv, *cons, *cmd, *log;
  int arg_i, mode;

  srv = cons = cmd = log = NULL;
  mode = TME_PLAN9_SCALE_AUTO;
  for (arg_i = 1; args[arg_i] != NULL; arg_i += 2) {
    if (args[arg_i + 1] == NULL) {
      break;
    }
    if (TME_ARG_IS(args[arg_i], "srv")) srv = args[arg_i + 1];
    else if (TME_ARG_IS(args[arg_i], "cons")) cons = args[arg_i + 1];
    else if (TME_ARG_IS(args[arg_i], "cmd")) cmd = args[arg_i + 1];
    else if (TME_ARG_IS(args[arg_i], "log")) log = args[arg_i + 1];
    else if (TME_ARG_IS(args[arg_i], "scale") && (mode = _tme_plan9_scale_parse(args[arg_i + 1])) >= 0) ;
    else break;
  }
  if (args[arg_i] != NULL) {
    tme_output_append_error(_output,
			    "%s %s [ srv NAME ] [ cons FILE ] [ cmd FILE ] [ log FILE ] [ scale { auto | 1x | 1.5x | 2x | half } ]",
			    _("usage:"),
			    args[0]);
    return (EINVAL);
  }

  /* start our data structure: */
  display = tme_new0(struct tme_plan9_display, 1);
  display->draw_ctl = display->draw_data = display->input_fd = -1;
  display->kbd_pid = display->mouse_pid = -1;
  display->scale_mode = mode;
  display->scale_now = TME_FB_XLAT_SCALE_NONE;
  display->fb_scale = TME_FB_XLAT_SCALE_NONE;
  display->hidpi = _tme_plan9_detect_hidpi();

  display->display.tme_display_keymods = _tme_plan9_keymods;
  display->display.tme_display_keyval_name = _tme_plan9_keyval_name;
  display->display.tme_display_keyval_from_name = _tme_plan9_keyval_from_name;
  display->display.tme_display_key_void_symbol = TME_PLAN9_NO_KEYSYM;
  display->display.tme_display_mouse_warp = TRUE;

  /* set the display-specific functions: */
  display->display.tme_display_init = _tme_plan9_display_init;
  display->display.tme_display_update = _tme_plan9_display_update;
  display->display.tme_screen_init = _tme_plan9_screen_init;
  display->display.tme_screen_resize = _tme_plan9_screen_resize;
  display->display.tme_screen_redraw = _tme_plan9_screen_redraw;

  /* the file server: */
  display->fs = _tme_plan9_fs_new(display, srv, cons, cmd, log);

  /* start the generic display: */
  tme_display_init(element, &display->display, sizeof(struct tme_plan9_screen));

  return (TME_OK);
}
