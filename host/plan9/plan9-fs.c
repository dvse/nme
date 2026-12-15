/* host/plan9/plan9-fs.c - a 9P2000 file server for the Plan 9 display: */

/*
 * The machine as files, posted at /srv/NAME.$user (NAME is the display's
 * srv argument, by default sun3),
 * served from inside nmesh by polling the srv pipe, as the Mac port
 * serves /srv/mac.$user:
 *
 *	ctl	read: status; write: reset (quit, to be started again), pause, resume, quit,
 *		scale { auto | 1x | 1.5x | 2x | half }, cmd <nmesh command>
 *	screen	a PNG of the frame buffer, taken when opened
 *	cons	serial line A, both ways (a read waits for output)
 *	log	the emulator's log file, taken when opened
 *
 * cons is relayed to and from the pipe end given as "cons", whose
 * other end is serial line A's device (nme/host/posix/serial); nmesh
 * commands (cmd) are written to the pipe end given as "cmd", whose
 * other end is nmesh's standard input (nmesh -i).
 */

#include <tme/common.h>

/* includes: */
#include "plan9-impl.h"
#include <p9_syscalls.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 9P message types: */
#define Tversion	100
#define Tauth		102
#define Tattach		104
#define Rerror		107
#define Tflush		108
#define Twalk		110
#define Topen		112
#define Tcreate		114
#define Tread		116
#define Twrite		118
#define Tclunk		120
#define Tremove		122
#define Tstat		124
#define Twstat		126

/* the files: */
#define NODE_ROOT	(0)
#define NODE_CTL	(1)
#define NODE_SCREEN	(2)
#define NODE_CONS	(3)
#define NODE_LOG	(4)
#define NODES		(5)
static const char * const _tme_plan9_fs_names[NODES] = { ".", "ctl", "screen", "cons", "log" };
static const tme_uint32_t _tme_plan9_fs_modes[NODES] = { 0x80000000 | 0555, 0664, 0444, 0660, 0444 };

#define FIDS		(64)
#define WAITERS		(32)
#define CONS_SIZE	(64 * 1024)
#define MSIZE		(64 * 1024)
#define NMEFS_NOFID	(0xffffffffU)
#define NMEFS_MAXWELEM	(16)
#define NMEFS_IOHDRSZ	(24U)

struct tme_plan9_fid {
  int used;
  tme_uint32_t fid;
  int node;
  int open;
  tme_uint8_t omode;
  tme_uint8_t *snap;
  unsigned long snap_len;
};

struct tme_plan9_wait {
  int used;
  tme_uint16_t tag;
  tme_uint32_t fid;
  tme_uint32_t count;
};

/* set by ctl's reset, for the exit status: */
static int _restarting;

struct tme_plan9_fs {
  struct tme_plan9_display *display;
  int pipe_fd;
  int srv_fd;
  char srv_path[128];
  int cons_fd;
  int cmd_fd;
  char log_path[256];
  char user[64];
  tme_uint32_t msize;
  tme_uint8_t *rx;
  unsigned long rx_len;
  tme_uint8_t *tx;
  struct tme_plan9_fid fids[FIDS];
  struct tme_plan9_wait waiters[WAITERS];
  tme_uint8_t cons[CONS_SIZE];
  unsigned long cons_head, cons_len;
  unsigned long cons_in, cons_out;
  int quitting;
};

/* little-endian 9P fields: */
static tme_uint8_t *
_put16(tme_uint8_t *p, unsigned int v) { p[0] = v; p[1] = v >> 8; return (p + 2); }
static tme_uint8_t *
_put32(tme_uint8_t *p, tme_uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; return (p + 4); }
static tme_uint8_t *
_put64(tme_uint8_t *p, tme_uint64_t v) { p = _put32(p, (tme_uint32_t) v); return (_put32(p, (tme_uint32_t) (v >> 32))); }
static tme_uint8_t *
_puts(tme_uint8_t *p, const char *s) { unsigned int n = strlen(s); p = _put16(p, n); memcpy(p, s, n); return (p + n); }
static unsigned int
_get16(const tme_uint8_t *p) { return (p[0] | (p[1] << 8)); }
static tme_uint32_t
_get32(const tme_uint8_t *p) { return (p[0] | (p[1] << 8) | (p[2] << 16) | ((tme_uint32_t) p[3] << 24)); }

static tme_uint8_t *
_qid(tme_uint8_t *p, int node)
{
  *p++ = (node == NODE_ROOT) ? 0x80 : 0x00;
  p = _put32(p, 0);
  return (_put64(p, node));
}

static void _error(struct tme_plan9_fs *fs, unsigned int tag, const char *msg);

/* this sends a reply, whose body starts at fs->tx + 7: */
static void
_reply(struct tme_plan9_fs *fs, int type, unsigned int tag, tme_uint8_t *end)
{
  tme_uint32_t size;

  if (fs->pipe_fd < 0 || fs->tx == NULL) return;
  size = end - fs->tx;
  if (type != (Tversion + 1) && type != Rerror && fs->msize >= 256 && size > fs->msize) {
    _error(fs, tag, "reply exceeds msize");
    return;
  }
  _put32(fs->tx, size);
  fs->tx[4] = type;
  _put16(fs->tx + 5, tag);
  p9_write(fs->pipe_fd, fs->tx, size);
}

static void
_error(struct tme_plan9_fs *fs, unsigned int tag, const char *msg)
{
  unsigned int n = strlen(msg);
  unsigned int max_n = (fs->msize > 16) ? (fs->msize - 9) : 250;
  tme_uint8_t *p = fs->tx + 7;
  if (max_n > 250) max_n = 250;
  if (n > max_n) n = max_n;
  p = _put16(p, n);
  memcpy(p, msg, n);
  _reply(fs, Rerror, tag, p + n);
}

/* a stat entry: */
static tme_uint8_t *
_stat(struct tme_plan9_fs *fs, tme_uint8_t *p, int node)
{
  tme_uint8_t *start;
  unsigned long length;

  length = (node == NODE_CONS) ? fs->cons_len : 0;
  start = p;
  p += 2;
  p = _put16(p, 0);
  p = _put32(p, 0);
  p = _qid(p, node);
  p = _put32(p, _tme_plan9_fs_modes[node]);
  p = _put32(p, 0);
  p = _put32(p, 0);
  p = _put64(p, length);
  p = _puts(p, _tme_plan9_fs_names[node]);
  p = _puts(p, fs->user);
  p = _puts(p, fs->user);
  p = _puts(p, fs->user);
  _put16(start, (p - start) - 2);
  return (p);
}

static struct tme_plan9_fid *
_fid(struct tme_plan9_fs *fs, tme_uint32_t fid, int create)
{
  int i, free_i;

  free_i = -1;
  for (i = 0; i < FIDS; i++) {
    if (fs->fids[i].used && fs->fids[i].fid == fid) {
      return (create ? NULL : &fs->fids[i]);
    }
    if (!fs->fids[i].used && free_i < 0) {
      free_i = i;
    }
  }
  if (!create || free_i < 0) {
    return (NULL);
  }
  memset(&fs->fids[free_i], 0, sizeof(fs->fids[free_i]));
  fs->fids[free_i].used = TRUE;
  fs->fids[free_i].fid = fid;
  return (&fs->fids[free_i]);
}

static void
_fid_free(struct tme_plan9_fid *f)
{
  tme_free(f->snap);
  memset(f, 0, sizeof(*f));
}

/* the status: */
static char *
_status(struct tme_plan9_fs *fs, unsigned long *_len)
{
  struct tme_plan9_display *d;
  const struct tme_screen *screen;
  const struct tme_fb_connection *fb;
  char *s;
  int fw, fh;

  d = fs->display;
  fw = fh = 0;
  screen = d->display.tme_display_screens;
  if (screen != NULL && screen->tme_screen_fb != NULL
      && (fb = (const struct tme_fb_connection *) screen->tme_screen_fb->tme_fb_connection.tme_connection_other) != NULL) {
    fw = fb->tme_fb_connection_width;
    fh = fb->tme_fb_connection_height;
  }
  s = tme_new(char, 1024);
  snprintf(s, 1024,
	   "state %s\n"
	   "scale %s %s\n"
	   "hidpi %d\n"
	   "window %dx%d at %d,%d%s\n"
	   "framebuffer %dx%d at %d,%d\n"
	   "frames %lu\n"
	   "draws %lu\n"
	   "attaches %lu\n"
	   "cons in %lu out %lu\n"
	   "srv %s\n",
	   d->paused ? "paused" : "running",
	   _tme_plan9_scale_name(d->scale_mode),
	   d->scale_now == TME_FB_XLAT_SCALE_DOUBLE ? "2x" : d->scale_now == TME_FB_XLAT_SCALE_HALF ? "half"
	   : d->scale_now == TME_PLAN9_FB_SCALE_3_2 ? "1.5x" : "1x",
	   d->hidpi,
	   d->win_maxx - d->win_minx, d->win_maxy - d->win_miny, d->win_minx, d->win_miny,
	   !d->attached ? " detached" : d->hidden ? " hidden" : "",
	   fw, fh, d->dst_x, d->dst_y,
	   d->frames, d->draws, d->attaches,
	   fs->cons_in, fs->cons_out,
	   fs->srv_path);
  *_len = strlen(s);
  return (s);
}

/* a whole file read into memory: */
static tme_uint8_t *
_slurp(const char *path, unsigned long *_len)
{
  tme_uint8_t *buf;
  unsigned long len, cap;
  int fd, n;

  *_len = 0;
  fd = p9_open(path, P9_OREAD);
  if (fd < 0) {
    return (NULL);
  }
  cap = 65536;
  len = 0;
  buf = tme_new(tme_uint8_t, cap);
  for (;;) {
    if (len == cap) {
      cap *= 2;
      buf = tme_renew(tme_uint8_t, buf, cap);
    }
    n = p9_read(fd, buf + len, cap - len);
    if (n <= 0) break;
    len += n;
  }
  p9_close(fd);
  *_len = len;
  return (buf);
}

/* a nmesh command, to nmesh's standard input: */
static int
_command(struct tme_plan9_fs *fs, const char *cmd)
{
  int n;

  if (fs->cmd_fd < 0) {
    return (FALSE);
  }
  n = strlen(cmd);
  return (p9_write(fs->cmd_fd, cmd, n) == n && p9_write(fs->cmd_fd, "\n", 1) == 1);
}

/* a ctl message: */
static const char *
_ctl(struct tme_plan9_fs *fs, char *msg)
{
  int mode;
  char *p;

  for (p = msg + strlen(msg); p > msg && (p[-1] == '\n' || p[-1] == ' '); *--p = '\0');
  if (!strcmp(msg, "pause")) {
    fs->display->paused = TRUE;
  }
  else if (!strcmp(msg, "resume")) {
    fs->display->paused = FALSE;
  }
  else if (!strcmp(msg, "reset")) {
    /* NME's "power up" of a running Sun-3 ends in a double fault (the
       machine is not all reset), so this quits as quit does, with the
       status "reset", and the sun3 script starts the machine again: */
    fs->quitting = 1;
    _restarting = 1;
  }
  else if (!strcmp(msg, "quit")) {
    /* exit: the disk saves its overlay as nmesh exits: */
    fs->quitting = 1;
  }
  else if (!strncmp(msg, "scale ", 6)) {
    if ((mode = _tme_plan9_scale_parse(msg + 6)) < 0) return ("scale auto, 1x, 1.5x, 2x or half");
    _tme_plan9_display_scale_mode(fs->display, mode);
  }
  else if (!strncmp(msg, "cmd ", 4)) {
    if (!_command(fs, msg + 4)) return ("no command pipe");
  }
  else {
    return ("reset, pause, resume, quit, scale MODE or cmd COMMAND");
  }
  return (NULL);
}

static void
_waiters_drop_fid(struct tme_plan9_fs *fs, tme_uint32_t fid)
{
  int k;
  for (k = 0; k < WAITERS; k++) {
    if (fs->waiters[k].used && fs->waiters[k].fid == fid) {
      fs->waiters[k].used = FALSE;
    }
  }
}

/* this answers waiting cons reads: */
static void
_cons_answer(struct tme_plan9_fs *fs)
{
  struct tme_plan9_wait *w;
  unsigned long n, i, maxio;
  tme_uint8_t *p;
  int k;

  maxio = (fs->msize > NMEFS_IOHDRSZ) ? (unsigned long) (fs->msize - NMEFS_IOHDRSZ) : 0;
  for (k = 0; k < WAITERS && fs->cons_len > 0; k++) {
    w = &fs->waiters[k];
    if (!w->used) continue;
    n = TME_MIN((unsigned long) w->count, fs->cons_len);
    if (n > maxio) n = maxio;
    p = fs->tx + 7;
    p = _put32(p, n);
    for (i = 0; i < n; i++) {
      *p++ = fs->cons[(fs->cons_head + i) % CONS_SIZE];
    }
    fs->cons_head = (fs->cons_head + n) % CONS_SIZE;
    fs->cons_len -= n;
    w->used = FALSE;
    _reply(fs, Tread + 1, w->tag, p);
  }
}

/* this takes serial line A's output from the pipe: */
static void
_cons_pump(struct tme_plan9_fs *fs)
{
  tme_uint8_t st[512], buf[4096];
  P9Dir dir;
  unsigned long i;
  int n;

  if (fs->cons_fd < 0) {
    return;
  }
  for (;;) {
    n = p9_fstat(fs->cons_fd, st, sizeof(st));
    if (n <= 0 || !p9_decode_dir(st, n, &dir) || dir.length == 0) {
      break;
    }
    n = p9_read(fs->cons_fd, buf, TME_MIN(sizeof(buf), dir.length));
    if (n <= 0) {
      break;
    }
    fs->cons_out += n;
    for (i = 0; i < (unsigned long) n; i++) {
      if (fs->cons_len == CONS_SIZE) {
	fs->cons_head = (fs->cons_head + 1) % CONS_SIZE;
	fs->cons_len--;
      }
      fs->cons[(fs->cons_head + fs->cons_len) % CONS_SIZE] = buf[i];
      fs->cons_len++;
    }
  }
  _cons_answer(fs);
}

/* this handles one 9P message: */
static void
_message(struct tme_plan9_fs *fs, tme_uint8_t *m, tme_uint32_t size)
{
  int type, i, n, node;
  unsigned int tag;
  struct tme_plan9_fid *f, *nf;
  tme_uint8_t *p, *q, *mend;
  tme_uint32_t count, msize, maxio, fid, newfid, afid;
  tme_uint64_t offset;
  unsigned long len;
  char name[256], *ctl;
  const char *err, *ver;

  if (size < 7) return;
  type = m[4];
  tag = _get16(m + 5);
  mend = m + size;
  p = fs->tx + 7;
  maxio = (fs->msize > NMEFS_IOHDRSZ) ? (fs->msize - NMEFS_IOHDRSZ) : 0;

  switch (type) {

  case Tversion:
    if (size < 13) { _error(fs, tag, "short Tversion"); return; }
    msize = _get32(m + 7);
    len = _get16(m + 11);
    if (13 + len > size) { _error(fs, tag, "truncated Tversion"); return; }
    if (msize < 256) { _error(fs, tag, "msize too small"); return; }
    if (msize > (tme_uint32_t) MSIZE) msize = (tme_uint32_t) MSIZE;
    fs->msize = msize;
    for (i = 0; i < FIDS; i++) if (fs->fids[i].used) _fid_free(&fs->fids[i]);
    memset(fs->waiters, 0, sizeof(fs->waiters));
    ver = (len >= 6 && memcmp(m + 13, "9P2000", 6) == 0) ? "9P2000" : "unknown";
    p = _put32(p, fs->msize);
    _reply(fs, Tversion + 1, tag, _puts(p, ver));
    return;

  case Tauth:
    _error(fs, tag, "no authentication required");
    return;

  case Tattach:
    if (size < 19) { _error(fs, tag, "short Tattach"); return; }
    fid = _get32(m + 7);
    afid = _get32(m + 11);
    q = m + 15;
    len = _get16(q); q += 2;
    if (q + len + 2 > mend) { _error(fs, tag, "truncated Tattach"); return; }
    q += len;
    len = _get16(q); q += 2;
    if (q + len > mend) { _error(fs, tag, "truncated Tattach"); return; }
    if (afid != NMEFS_NOFID) { _error(fs, tag, "auth not supported"); return; }
    if (fid == NMEFS_NOFID) { _error(fs, tag, "invalid fid"); return; }
    f = _fid(fs, fid, TRUE);
    if (f == NULL) { _error(fs, tag, "fid in use"); return; }
    f->node = NODE_ROOT;
    _reply(fs, Tattach + 1, tag, _qid(p, NODE_ROOT));
    return;

  case Tflush:
    if (size < 9) { _error(fs, tag, "short Tflush"); return; }
    for (i = 0; i < WAITERS; i++) {
      if (fs->waiters[i].used && fs->waiters[i].tag == _get16(m + 7)) fs->waiters[i].used = FALSE;
    }
    _reply(fs, Tflush + 1, tag, p);
    return;

  case Twalk:
    if (size < 17) { _error(fs, tag, "short Twalk"); return; }
    fid = _get32(m + 7);
    newfid = _get32(m + 11);
    n = _get16(m + 15);
    if (n > NMEFS_MAXWELEM) { _error(fs, tag, "too many path elements"); return; }
    f = _fid(fs, fid, FALSE);
    if (f == NULL) { _error(fs, tag, "unknown fid"); return; }
    if (f->open) { _error(fs, tag, "cannot walk open fid"); return; }
    if (newfid == NMEFS_NOFID) { _error(fs, tag, "invalid fid"); return; }
    if (newfid != fid && _fid(fs, newfid, FALSE) != NULL) { _error(fs, tag, "fid in use"); return; }

    /* Validate wire lengths of all elements up front */
    q = m + 17;
    for (i = 0; i < n; i++) {
      if (q + 2 > mend) { _error(fs, tag, "truncated Twalk"); return; }
      len = _get16(q);
      q += 2;
      if (q + len > mend) { _error(fs, tag, "truncated Twalk name"); return; }
      q += len;
    }
    if (n > 0 && f->node != NODE_ROOT) { _error(fs, tag, "not a directory"); return; }

    node = f->node;
    q = m + 17;
    p = _put16(p, 0);
    for (i = 0; i < n; i++) {
      len = _get16(q);
      q += 2;
      if (len == 0 || len >= sizeof(name) || memchr(q, 0, len) != NULL) {
	break;
      }
      memcpy(name, q, len);
      name[len] = '\0';
      q += len;
      if (node != NODE_ROOT) break;
      if (!strcmp(name, ".")) break;
      if (!strcmp(name, "..")) { node = NODE_ROOT; }
      else {
	for (node = 1; node < NODES && strcmp(name, _tme_plan9_fs_names[node]); node++);
	if (node == NODES) break;
      }
      p = _qid(p, node);
    }
    if (i == 0 && n > 0) { _error(fs, tag, "file does not exist"); return; }
    _put16(fs->tx + 7, i);
    if (i == n) {
      if (newfid != fid) {
	nf = _fid(fs, newfid, TRUE);
	if (nf == NULL) { _error(fs, tag, "fid table full"); return; }
	nf->node = node;
      }
      else {
	f->node = node;
      }
    }
    _reply(fs, Twalk + 1, tag, p);
    return;

  case Topen:
    if (size < 12) { _error(fs, tag, "short Topen"); return; }
    fid = _get32(m + 7);
    f = _fid(fs, fid, FALSE);
    if (f == NULL) { _error(fs, tag, "unknown fid"); return; }
    if (f->open) { _error(fs, tag, "fid already open"); return; }
    {
      tme_uint8_t mode = m[11];
      tme_uint8_t acc = mode & 3;
      tme_uint32_t perm = _tme_plan9_fs_modes[f->node];
      if (acc == 3 || (mode & P9_ORCLOSE) != 0) {
	_error(fs, tag, "permission denied");
	return;
      }
      if (f->node == NODE_ROOT) {
	if (acc != P9_OREAD || (mode & P9_OTRUNC) != 0) {
	  _error(fs, tag, "permission denied");
	  return;
	}
      }
      else {
	if ((acc == P9_OWRITE || acc == P9_ORDWR || (mode & P9_OTRUNC) != 0) && (perm & 0222) == 0) {
	  _error(fs, tag, "permission denied");
	  return;
	}
      }
      tme_free(f->snap);
      f->snap = NULL;
      f->snap_len = 0;
      if (f->node == NODE_SCREEN) {
	if (_tme_plan9_screen_png(fs->display, &f->snap, &f->snap_len) != TME_OK) {
	  _error(fs, tag, "no screen yet");
	  return;
	}
      }
      else if (f->node == NODE_LOG) {
	f->snap = _slurp(fs->log_path, &f->snap_len);
      }
      else if (f->node == NODE_CTL) {
	f->snap = (tme_uint8_t *) _status(fs, &f->snap_len);
      }
      f->open = TRUE;
      f->omode = mode;
    }
    p = _qid(p, f->node);
    _reply(fs, Topen + 1, tag, _put32(p, maxio));
    return;

  case Tcreate:
    if (size < 18) { _error(fs, tag, "short Tcreate"); return; }
    f = _fid(fs, _get32(m + 7), FALSE);
    if (f == NULL) { _error(fs, tag, "unknown fid"); return; }
    if (f->open) { _error(fs, tag, "cannot create on open fid"); return; }
    if (f->node != NODE_ROOT) { _error(fs, tag, "not a directory"); return; }
    _error(fs, tag, "permission denied");
    return;

  case Tread:
    if (size < 23) { _error(fs, tag, "short Tread"); return; }
    fid = _get32(m + 7);
    f = _fid(fs, fid, FALSE);
    if (f == NULL) { _error(fs, tag, "unknown fid"); return; }
    if (!f->open) { _error(fs, tag, "fid not open"); return; }
    if ((f->omode & 3) == P9_OWRITE) { _error(fs, tag, "permission denied"); return; }
    offset = _get32(m + 11) | ((tme_uint64_t) _get32(m + 15) << 32);
    if ((tme_int64_t) offset < 0) { _error(fs, tag, "negative offset"); return; }
    count = TME_MIN(_get32(m + 19), maxio);
    q = p + 4;
    if (f->node == NODE_ROOT) {
      /* the directory, whole entries from the offset: */
      tme_uint8_t dir[1024], *e, *d;
      unsigned long dlen;
      d = dir;
      for (node = 1; node < NODES; node++) d = _stat(fs, d, node);
      dlen = (unsigned long) (d - dir);
      if (offset < dlen) {
	int aligned = (offset == 0);
	for (e = dir; e < d && (unsigned long) (e - dir) < offset; ) {
	  unsigned long elen = 2 + _get16(e);
	  e += elen;
	  if ((unsigned long) (e - dir) == offset) { aligned = TRUE; break; }
	}
	if (!aligned) {
	  _error(fs, tag, "invalid directory offset");
	  return;
	}
	if (count > 0) {
	  while (e < d && (unsigned long) (q - (p + 4)) + 2 + _get16(e) <= count) {
	    memcpy(q, e, 2 + _get16(e));
	    q += 2 + _get16(e);
	    e += 2 + _get16(e);
	  }
	  if (q == p + 4) {
	    _error(fs, tag, "buffer too small for directory entry");
	    return;
	  }
	}
      }
    }
    else if (f->node == NODE_CONS) {
      if (count > 0) {
	if (fs->cons_len == 0) {
	  for (i = 0; i < WAITERS && fs->waiters[i].used; i++);
	  if (i == WAITERS) { _error(fs, tag, "too many readers"); return; }
	  fs->waiters[i].used = TRUE;
	  fs->waiters[i].tag = tag;
	  fs->waiters[i].fid = fid;
	  fs->waiters[i].count = count;
	  return;
	}
	len = TME_MIN((unsigned long) count, fs->cons_len);
	for (n = 0; (unsigned long) n < len; n++) *q++ = fs->cons[(fs->cons_head + n) % CONS_SIZE];
	fs->cons_head = (fs->cons_head + len) % CONS_SIZE;
	fs->cons_len -= len;
      }
    }
    else if (f->snap != NULL && offset < f->snap_len && count > 0) {
      len = TME_MIN((unsigned long) count, (unsigned long) (f->snap_len - offset));
      memcpy(q, f->snap + offset, len);
      q += len;
    }
    _put32(p, q - (p + 4));
    _reply(fs, Tread + 1, tag, q);
    return;

  case Twrite:
    if (size < 23) { _error(fs, tag, "short Twrite"); return; }
    fid = _get32(m + 7);
    f = _fid(fs, fid, FALSE);
    if (f == NULL) { _error(fs, tag, "unknown fid"); return; }
    if (!f->open) { _error(fs, tag, "fid not open"); return; }
    if ((f->omode & 3) != P9_OWRITE && (f->omode & 3) != P9_ORDWR) {
      _error(fs, tag, "permission denied");
      return;
    }
    if (f->node == NODE_ROOT) { _error(fs, tag, "is a directory"); return; }
    offset = _get32(m + 11) | ((tme_uint64_t) _get32(m + 15) << 32);
    if ((tme_int64_t) offset < 0) { _error(fs, tag, "negative offset"); return; }
    count = _get32(m + 19);
    if (count > size - 23) { _error(fs, tag, "bad write"); return; }
    if (count > maxio) { _error(fs, tag, "write count too large"); return; }
    if (f->node == NODE_CONS) {
      int nw;
      if (fs->cons_fd < 0) {
	_error(fs, tag, "serial line A not connected");
	return;
      }
      nw = (count > 0) ? p9_write(fs->cons_fd, m + 23, count) : 0;
      if (nw < 0) {
	_error(fs, tag, "serial line A write failed");
	return;
      }
      fs->cons_in += (unsigned long) nw;
      count = (tme_uint32_t) nw;
    }
    else if (f->node == NODE_CTL) {
      if (count > 4096) { _error(fs, tag, "ctl command too long"); return; }
      if (count > 0 && memchr(m + 23, 0, count) != NULL) {
	_error(fs, tag, "invalid NUL byte in ctl command");
	return;
      }
      ctl = tme_new(char, count + 1);
      memcpy(ctl, m + 23, count);
      ctl[count] = '\0';
      err = _ctl(fs, ctl);
      tme_free(ctl);
      if (err != NULL) { _error(fs, tag, err); return; }
    }
    else {
      _error(fs, tag, "permission denied");
      return;
    }
    _reply(fs, Twrite + 1, tag, _put32(p, count));
    return;

  case Tclunk:
    if (size < 11) { _error(fs, tag, "short Tclunk"); return; }
    fid = _get32(m + 7);
    f = _fid(fs, fid, FALSE);
    if (f == NULL) { _error(fs, tag, "unknown fid"); return; }
    _waiters_drop_fid(fs, fid);
    _fid_free(f);
    _reply(fs, Tclunk + 1, tag, p);
    return;

  case Tremove:
    if (size < 11) { _error(fs, tag, "short Tremove"); return; }
    fid = _get32(m + 7);
    f = _fid(fs, fid, FALSE);
    if (f == NULL) { _error(fs, tag, "unknown fid"); return; }
    _waiters_drop_fid(fs, fid);
    _fid_free(f);
    _error(fs, tag, "permission denied");
    return;

  case Tstat:
    if (size < 11) { _error(fs, tag, "short Tstat"); return; }
    f = _fid(fs, _get32(m + 7), FALSE);
    if (f == NULL) { _error(fs, tag, "unknown fid"); return; }
    q = _stat(fs, p + 2, f->node);
    _put16(p, q - (p + 2));
    _reply(fs, Tstat + 1, tag, q);
    return;

  case Twstat:
    if (size < 13) { _error(fs, tag, "short Twstat"); return; }
    fid = _get32(m + 7);
    len = _get16(m + 11);
    if (len < 49 || 13 + len > size) { _error(fs, tag, "bad Twstat"); return; }
    f = _fid(fs, fid, FALSE);
    if (f == NULL) { _error(fs, tag, "unknown fid"); return; }
    if (f->node != NODE_CTL && f->node != NODE_CONS) {
      _error(fs, tag, "permission denied");
      return;
    }
    {
      P9Dir d;
      if (!p9_decode_dir(m + 13, (tme_uint32_t) len, &d)) {
	_error(fs, tag, "bad stat buffer");
	return;
      }
      if (d.length != (tme_uint64_t) -1 && d.length != 0) {
	_error(fs, tag, "wstat not supported");
	return;
      }
    }
    _reply(fs, Twstat + 1, tag, p);
    return;

  default:
    _error(fs, tag, "operation not supported");
    return;
  }
}

/* this serves what has come in: */
int
_tme_plan9_fs_poll(struct tme_plan9_fs *fs)
{
  tme_uint8_t st[512];
  P9Dir dir;
  tme_uint32_t size;
  int n, did;

  if (fs == NULL || fs->pipe_fd < 0) {
    return (FALSE);
  }
  _cons_pump(fs);
  did = FALSE;
  for (;;) {
    n = p9_fstat(fs->pipe_fd, st, sizeof(st));
    if (n <= 0 || !p9_decode_dir(st, n, &dir) || dir.length == 0) {
      break;
    }
    n = p9_read(fs->pipe_fd, fs->rx + fs->rx_len, TME_MIN((unsigned long) dir.length, 2 * MSIZE - fs->rx_len));
    if (n <= 0) {
      p9_close(fs->pipe_fd);
      fs->pipe_fd = -1;
      break;
    }
    fs->rx_len += n;
    did = TRUE;
    while (fs->rx_len >= 4) {
      size = _get32(fs->rx);
      if (size < 7 || size > 2 * MSIZE ||
	  (fs->rx_len >= 5 && fs->rx[4] != Tversion && size > fs->msize)) {
	if (fs->rx_len >= 7) _error(fs, _get16(fs->rx + 5), "invalid 9P message length");
	fs->rx_len = 0;
	break;
      }
      if (fs->rx_len < size) break;
      _message(fs, fs->rx, size);
      memmove(fs->rx, fs->rx + size, fs->rx_len - size);
      fs->rx_len -= size;
    }
    if (fs->rx_len == 2 * MSIZE) {
      fs->rx_len = 0;
    }
  }

  /* quit, now that the message has its reply: */
  if (fs->quitting) {
    p9_remove(fs->srv_path);
    if (fs->display->kbd_pid > 0 || fs->display->mouse_pid > 0) {
      char path[64];
      int fd, k, pids[2] = { fs->display->kbd_pid, fs->display->mouse_pid };
      for (k = 0; k < 2; k++) {
	if (pids[k] <= 0) continue;
	snprintf(path, sizeof(path), "/proc/%d/ctl", pids[k]);
	if ((fd = p9_open(path, P9_OWRITE)) >= 0) { p9_write(fd, "kill", 4); p9_close(fd); }
      }
    }
    exit(0);
  }
  return (did);
}

/* this waits a little, serving, while the machine is paused: */
int
_tme_plan9_fs_wait(struct tme_plan9_fs *fs, int ms)
{
  if (!_tme_plan9_fs_poll(fs)) {
    p9_sleep(ms);
  }
  return (TRUE);
}

/* the last thing at exit (this is the first handler set: the display
   comes before the disk in the machine's configuration, so the disk
   has saved its overlay by now): after ctl's reset the exit status is
   reset, for the script that starts the machine again: */
static void
_tme_plan9_fs_exit(void)
{
  if (_restarting) {
    fflush(NULL);
    p9_exits("reset");
  }
}

/* this posts the server: */
struct tme_plan9_fs *
_tme_plan9_fs_new(struct tme_plan9_display *display, const char *srv, const char *cons, const char *cmd, const char *log)
{
  struct tme_plan9_fs *fs;
  char fdstr[16];
  int p[2], n;

  fs = tme_new0(struct tme_plan9_fs, 1);
  fs->display = display;
  fs->cons_fd = fs->cmd_fd = -1;
  if (!_tme_plan9_read_user(fs->user, sizeof(fs->user))) {
    snprintf(fs->user, sizeof(fs->user), "glenda");
  }
  if (srv != NULL) {
    snprintf(fs->srv_path, sizeof(fs->srv_path), "/srv/%s.%s", srv, fs->user);
  }
  else {
    snprintf(fs->srv_path, sizeof(fs->srv_path), "/srv/sun3.%s", fs->user);
  }
  if (log != NULL) {
    snprintf(fs->log_path, sizeof(fs->log_path), "%s", log);
  }
  if (cons != NULL) {
    fs->cons_fd = p9_open(cons, P9_ORDWR);
  }
  if (cmd != NULL) {
    fs->cmd_fd = p9_open(cmd, P9_OWRITE);
  }
  if (p9_pipe(p) < 0) {
    if (fs->cons_fd >= 0) p9_close(fs->cons_fd);
    if (fs->cmd_fd >= 0) p9_close(fs->cmd_fd);
    tme_free(fs);
    return (NULL);
  }
  p9_remove(fs->srv_path);
  fs->srv_fd = p9_create(fs->srv_path, P9_OWRITE | P9_ORCLOSE | P9_OCEXEC, 0600);
  n = snprintf(fdstr, sizeof(fdstr), "%d", p[1]);
  if (fs->srv_fd < 0 || p9_write(fs->srv_fd, fdstr, n) != n) {
    if (fs->srv_fd >= 0) p9_close(fs->srv_fd);
    if (fs->cons_fd >= 0) p9_close(fs->cons_fd);
    if (fs->cmd_fd >= 0) p9_close(fs->cmd_fd);
    p9_close(p[0]);
    p9_close(p[1]);
    tme_free(fs);
    return (NULL);
  }
  p9_close(p[1]);
  fs->pipe_fd = p[0];
  atexit(_tme_plan9_fs_exit);
  fs->msize = MSIZE;
  fs->rx = tme_new(tme_uint8_t, 2 * MSIZE);
  fs->tx = tme_new(tme_uint8_t, MSIZE + 64);
  return (fs);
}
