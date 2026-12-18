/* host/plan9/plan9-impl.h - implementation header for the Plan 9 display and its file server: */

/*
 * The Plan 9 host puts the emulated frame buffer in a window of the
 * desk (/dev/draw), takes the keyboard and the mouse from /dev/kbd and
 * /dev/mouse, and serves the machine as files over 9P (plan9-fs.c).
 * It is written for hyperplan9's POSIX C library, whose p9_syscalls.h
 * gives the Plan 9 system calls.
 */

#ifndef _HOST_PLAN9_IMPL_H
#define _HOST_PLAN9_IMPL_H

#include <tme/common.h>
#include <tme/display.h>

/* the scale modes: */
#define TME_PLAN9_SCALE_AUTO	(0)
#define TME_PLAN9_SCALE_1X	(1)
#define TME_PLAN9_SCALE_2X	(2)
#define TME_PLAN9_SCALE_HALF	(3)
#define TME_PLAN9_SCALE_3_2	(4)

/* three window pixels for two of the frame buffer's, as a scale in
   force beside NME's TME_FB_XLAT_SCALE_* (half 1, none 2, double 4): */
#define TME_PLAN9_FB_SCALE_3_2	(3)

/* our screen: */
struct tme_plan9_screen {

  /* the generic screen structure: */
  struct tme_screen screen;

  /* the image NME translates the frame buffer into (XRGB32), and
     what of it was last sent to the window: */
  tme_uint8_t *image;
  unsigned int image_width;
  unsigned int image_height;

  /* a copy of the emulated frame buffer as last drawn, to find the
     rows that changed: */
  tme_uint8_t *shadow;
  unsigned long shadow_size;
  int redraw_all;
  int untranslated;		/* the image is new: NME has not translated into it yet */

  /* the colour map the window was last drawn with (a colour frame
     buffer's; a new one changes rows whose bytes are the same): */
  tme_uint32_t *map;
  tme_uint32_t map_count;
};

/* our display: */
struct tme_plan9_display {

  /* the generic display structure (must be first): */
  struct tme_display display;

  /* /dev/draw: */
  int draw_ctl;
  int draw_data;
  int attached;
  int hidden;
  int has_winname;
  char winname[128];
  int win_minx, win_miny, win_maxx, win_maxy;
  tme_uint32_t margin_rgba;
  tme_uint8_t *draw_buf;
  unsigned long draw_buf_size;

  /* where the image is in the window, and its scale: */
  int dst_x, dst_y;
  int scale_mode;
  int scale_now;	/* TME_FB_XLAT_SCALE_* in force */
  int fb_scale;		/* the scale NME translates at (2x is doubled here) */
  int hidpi;
  int clear;

  /* the input pumps (cat /dev/kbd, cat /dev/mouse) and their pipe: */
  int input_fd;
  int kbd_pid, mouse_pid;
  tme_uint8_t input_buf[1024];
  unsigned int input_len;
  tme_uint32_t keys_down[32];
  unsigned int keys_down_count;
  int mouse_buttons;
  int mouse_x, mouse_y;
  unsigned long mouse_last_ms;
  unsigned long mouse_sync_ms;	/* when the pointer was sent into the corner */
  int ptr_x, ptr_y;		/* where the guest's pointer is, in the frame buffer */
  int ptr_want_x, ptr_want_y;	/* where it is to go: under the desk's */
  tme_uint8_t mouse_corner[32 * 32];	/* the frame buffer's top left corner, last seen (32 pixels square, up to 8 bits a pixel) */
  int mouse_corner_moved;		/* whether it changed since the pointer was sent */
  unsigned long mouse_corner_ms;	/* when it last changed */
  int mouse_sent;			/* the buttons as sent to the guest */
  int mouse_tries;			/* moves into the corner since the guest's pointer was last seen to get there */
  int mouse_from_corner;		/* whether the guest's pointer was in the corner already, as far as known */
  struct { int buttons, x, y; } mouse_held[16];	/* the buttons' changes, and where they came, while the pointer was on its way to the corner */
  unsigned int mouse_held_count;

  /* whether the guest's window system has the screen, so that the
     mouse is passed on (see _tme_plan9_guest_ws): */
  int guest_ws;
  int map_console_seen;		/* a colour map of two colours or fewer came after one of more (SunOS's text console after the PROM) */
  unsigned int map_colours;	/* the distinct colours of the last colour map */
  unsigned long map_changed_ms;	/* when the colour map last changed */

  /* characters typed with no key down, waiting their turn: */
  tme_uint32_t chars[256];
  unsigned int chars_head, chars_len;
  tme_uint32_t chars_mod;	/* the modifier key last let go, or 0 */
  unsigned long chars_ready_ms;	/* when NME will have passed that release on (its clock) */
  int input_held;		/* key messages wait in input_buf for that */

  /* counts: */
  unsigned long frames;
  unsigned long draws;
  unsigned long attaches;

  /* the file server: */
  struct tme_plan9_fs *fs;
  int paused;
};

/* the display: */
int _tme_plan9_read_user _TME_P((char *, int));
void _tme_plan9_display_scale_mode _TME_P((struct tme_plan9_display *, int));
const char *_tme_plan9_scale_name _TME_P((int));
int _tme_plan9_scale_parse _TME_P((const char *));
int _tme_plan9_screen_png _TME_P((struct tme_plan9_display *, tme_uint8_t **, unsigned long *));

/* the file server: */
struct tme_plan9_fs *_tme_plan9_fs_new _TME_P((struct tme_plan9_display *, const char *srv, const char *cons, const char *cmd, const char *log));
int _tme_plan9_fs_poll _TME_P((struct tme_plan9_fs *));
int _tme_plan9_fs_wait _TME_P((struct tme_plan9_fs *, int ms));

#endif /* !_HOST_PLAN9_IMPL_H */
