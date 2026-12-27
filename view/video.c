/* video.c - the unit's own H.264 decoder (Renesas OpenMAX IL, libomxr_core.dll), used the way the unit's DecoderFilterH264.dll
 * uses it, and the pictures it makes. From SensusAuto, whose decoder this is.
 *
 *   carplay.c -> queue -> [decoder thread] -> OMX -> [picture thread]: copy -> one of three pictures -> the drawing thread
 *
 * An IHU 3.0 has no such library, and its one decoder is the unit's own player's. There FFmpeg's decoder does it on the processor:
 *
 *   carplay.c -> queue -> [decoder thread]: h264_decode, copy -> one of four pictures -> the drawing thread
 *
 * The parameter numbers and structures were read out of the unit's DLLs. Structures are arrays of 32-bit words here. */
#include "unit.h"
#include "h264.h"
#include "../ihu/h264/h264.h"

enum { STATE_LOADED = 1, STATE_IDLE = 2, STATE_RUN = 3, CMD_STATE = 0 };
enum { P_VIDEO_INIT = 0x01000004, P_PORT = 0x02000001, P_FORMAT = 0x06000001, P_STORE_UNIT = 0x7F005000 };
enum { FLAG_EOS = 1, FLAG_END_OF_FRAME = 0x10, NV12 = 0x15, TRY_LATER = (int)0x80001011 };

typedef struct {                                       /* OMX_BUFFERHEADERTYPE */
  u32 size, version; u8 *data; u32 room, filled, offset; void *app, *platform, *in_private, *out_private, *mark, *mark_data;
  u32 ticks, pad, time_lo, time_hi, flags, out_port, in_port;
} omx_buffer;
typedef char buffer_check[__builtin_offsetof(omx_buffer, flags) == 0x40 && __builtin_offsetof(omx_buffer, ticks) == 0x30 ? 1 : -1];
typedef struct omx {                                   /* OMX_COMPONENTTYPE */
  u32 size, version; void *component, *app; void *get_version;
  int (*command)(struct omx *, u32, u32, void *);
  int (*get)(struct omx *, u32, void *); int (*set)(struct omx *, u32, void *);
  void *get_config, *set_config, *extension; int (*state)(struct omx *, u32 *); void *tunnel, *use;
  int (*allocate)(struct omx *, omx_buffer **, u32, void *, u32); int (*release)(struct omx *, u32, omx_buffer *);
  int (*empty)(struct omx *, omx_buffer *); int (*fill)(struct omx *, omx_buffer *);
} omx;
typedef char omx_check[__builtin_offsetof(omx, command) == 0x14 && __builtin_offsetof(omx, allocate) == 0x38 && __builtin_offsetof(omx, empty) == 0x40 ? 1 : -1];

/* ---- what is asked for ---- */
static struct { int w, h, x, y, cw, ch; } want, now;       /* now: what the open decoder was opened for */
static volatile int asked, wanted;                     /* asked: counts video_start and video_stop; wanted: 1 after a start */
static lock lk;
static HANDLE work, room, state_event, filled_event;
volatile unsigned video_pictures;
volatile int video_failed, video_broken, video_rate, video_took;

/* ---- the queue from carplay.c ---- */
#define SLOTS 24
static struct { u8 *p; u32 n, cap, ts; int config; } slot[SLOTS];
static u32 slot_in, slot_out, slots_full;
static u32 in_use = SLOTS;                             /* the slot the decoder reads; SLOTS: none */

/* ---- the pictures ---- */
enum { PICTURES = 3 };                                 /* of the unit's decoder: the newest, the one on the screen, and one that is filled */
static u8 *picture[PICTURES];
static u32 picture_room;
/* ---- of the decoder on the processor ---- */
static u32 cores = 1, core_seen;                       /* core_seen: a bit for each that has decoded a picture */
static DWORD (*which_core)(void);
static BOOL (*idle_time)(DWORD, DWORD *);               /* ms that a processor had nothing to do; the first is 1 */
static u32 pictures_in, key_in, key_out;               /* numbers of pictures: the last one, the last key picture that went in, and that came out */
static volatile u32 failed;                            /* the last one that is broken. Nothing is shown from it on until the next key picture */

static HANDLE worker_is[H264_WORKERS];
static void let_go_of(h264_picture *p) { if (p->of) h264_release(p); p->of = 0; }      /* under lk */

static int pic_w, pic_h, pic_row, newest = -1, showing = -1, is_fresh, picture_mode;
static h264_picture got_now[H264_WORKERS], next_one, on_screen;      /* of the one on the processor: its own pictures, held. `of` 0: none */

void video_push(const u8 *p, u32 n, u32 ts, int config)
{
  lock_in(&lk);
  if (slot_in - slot_out >= SLOTS || slot_in % SLOTS == in_use || !wanted) {
    if (slots_full++ < 5) LOGE("[video] a picture is lost: %s", wanted ? "the decoder does not keep up" : "nothing is started");
    lock_out(&lk);
    return;
  }
  u32 i = slot_in % SLOTS;
  if (slot[i].cap < n + H264_PADDING) {
    u32 cap = (n + H264_PADDING + 65535) & ~65535u;
    if (slot[i].p) ihu_free(slot[i].p);
    slot[i].p = ihu_alloc(cap);
    slot[i].cap = slot[i].p ? cap : 0;
  }
  if (slot[i].cap >= n + H264_PADDING) { copy_fast(slot[i].p, p, n); memset(slot[i].p + n, 0, H264_PADDING); slot[i].n = n; slot[i].ts = ts; slot[i].config = config; slot_in++; }
  else LOGE("[video] no memory for a picture of %u bytes", n);
  lock_out(&lk);
  SetEvent(work);
}

int video_room(void) { return SLOTS - (int)(slot_in - slot_out); }

/* ---- the decoder ---- */
static struct {
  HANDLE dll; int (*init)(void), (*deinit)(void), (*get)(omx **, const char *, void *, void *), (*release)(omx *), (*log_mode)(u32);
} lib;
#ifndef SECOND
int omx_open;                                          /* decoders of both copies of this file: OMX_Deinit ends it for all of them */
#else
extern int omx_open;
#endif
static omx *dec;
static volatile u32 at_state;
static volatile int broken;                            /* errors since the last picture */
#define PORT_WORDS 24
static u32 port[2][PORT_WORDS];
static u32 first_port;
#define MOST 32
static omx_buffer *in_all[MOST], *out_all[MOST];
static omx_buffer *in_free[MOST], *out_full[64];
static volatile u32 in_put, in_got, out_put, out_got;
static u32 fed, fed_bytes, ready_told;
static int soft;                                       /* 1: no such library, so it is decoded on the processor */

static int on_omx_event(omx *h, void *app, u32 event, u32 a, u32 b, void *p)
{
  (void)h; (void)app; (void)p;
  if (event == 0) { LOGD("[video] done: command %u, %u", a, b); if (a == CMD_STATE) { at_state = b; SetEvent(state_event); } }
  else if (event == 1) { LOGE("[video] the decoder reports error %x (%u)", a, b); if (a != 0x80001005u) broken++; }
  else if (event == 3) LOG("[video] the decoder has new settings for port %u (%x)", a, b);
  else LOGD("[video] decoder event %u: %x %x", event, a, b);
  return 0;
}
static int on_emptied(omx *h, void *app, omx_buffer *b) { (void)h; (void)app; lock_in(&lk); in_free[in_put++ % MOST] = b; lock_out(&lk); SetEvent(room); return 0; }
static int on_filled(omx *h, void *app, omx_buffer *b) { (void)h; (void)app; lock_in(&lk); out_full[out_put++ % 64] = b; lock_out(&lk); SetEvent(filled_event); return 0; }
static void *const callbacks[3] = { (void *)on_omx_event, (void *)on_emptied, (void *)on_filled };

static int go_to(u32 state, const char *name)
{
  ResetEvent(state_event);
  int e = dec->command(dec, CMD_STATE, state, 0);
  LOGD("[video] to state %s: %x", name, e);
  return e;
}
static int reached(u32 state, const char *name)
{
  for (u32 t = GetTickCount(); GetTickCount() - t < 2000; ) { if (at_state == state) return 1; WaitForSingleObject(state_event, 50); }
  LOGE("[video] the decoder does not reach the state %s", name);
  return 0;
}

static void show_port(const char *when, const u32 *p)
{
  LOG("[video] port %u, %s: %u buffers (at least %u) of %u bytes, %ux%u, row %d, rows %u, coding %x, colour %x", p[2], when, p[4], p[5], p[6], p[12], p[13], (int)p[14], p[15], p[19], p[20]);
}

static int shut(void)
{
  if (soft && h264_most) { LOG("[video] closing the decoder, %u pictures were given to it, %u kB; it had %u kB of memory at most", fed, fed_bytes >> 10, h264_most >> 10); h264_close(); h264_most = 0; }
  if (!dec) return 0;
  LOG("[video] closing the decoder, %u pictures were given to it, %u kB", fed, fed_bytes >> 10);
  if (at_state == STATE_RUN && !go_to(STATE_IDLE, "idle")) reached(STATE_IDLE, "idle");
  if (at_state == STATE_IDLE) go_to(STATE_LOADED, "loaded");
  lock_in(&lk); picture_mode = 0; lock_out(&lk);
  for (int i = 0; i < MOST; i++) {
    if (in_all[i]) dec->release(dec, first_port, in_all[i]);
    if (out_all[i]) dec->release(dec, first_port + 1, out_all[i]);
    in_all[i] = out_all[i] = 0;
  }
  reached(STATE_LOADED, "loaded");
  int e = lib.release(dec), f = __sync_sub_and_fetch(&omx_open, 1) == 0 && lib.deinit ? lib.deinit() : 0;
  LOGD("[video] released: %x %x", e, f);
  dec = 0;
  return 0;
}

#define TRY(what, call) do { int e_ = (call); LOGD("[video] " what ": %x", e_); if (e_) { LOGE("[video] " what " failed: %x", e_); return 0; } } while (0)

static int open_decoder(int w, int h)
{
  u32 init[4] = { 16, 0 }, unit[4] = { 16, 0 };
  if (soft) {
    fed = fed_bytes = ready_told = 0;
    failed = key_in = key_out = pictures_in;           /* it begins with a key picture */
    int n = cores < 2 || !setting[SET_CORES] ? 1 : cores > 3 && setting[SET_THIRD] ? 3 : 2;
    if (!h264_open(n) && !h264_open(n = 1)) { LOGE("[video] the decoder cannot be opened"); return 0; }
    int priority = n + 1 >= (int)cores ? 252 : setting[SET_FIRST] ? 250 : 251;      /* with one processor left or none, all else would wait for them */
    for (int k = 0; k < n; k++) if (!thread_priority(worker_is[k], priority)) LOGE("[video] priority %d is refused, error %u", priority, GetLastError());
    LOG("[video] the decoder on the processor runs, %d pictures at a time, priority %d", n, priority);
    return 1;
  }
  if (!lib.dll) {
    if (!(lib.dll = dll_load("libomxr_core.dll"))) return 0;
    lib.init = dll_function(lib.dll, "OMX_Init"); lib.deinit = dll_function(lib.dll, "OMX_Deinit");
    lib.get = dll_function(lib.dll, "OMX_GetHandle"); lib.release = dll_function(lib.dll, "OMX_FreeHandle"); lib.log_mode = dll_function(lib.dll, "OMXR_SetLogMode");
    if (!lib.init || !lib.get || !lib.release) { lib.dll = 0; return 0; }
  }
  if (lib.log_mode) lib.log_mode(0);
  broken = 0; at_state = STATE_LOADED;
  in_put = in_got = out_put = out_got = 0; fed = fed_bytes = ready_told = 0;
  TRY("OMX_Init", lib.init());
  TRY("OMX_GetHandle", lib.get(&dec, "OMX.RENESAS.VIDEO.DECODER.H264", 0, (void *)callbacks));
  if (!dec) return 0;
  __sync_add_and_fetch(&omx_open, 1);
  TRY("video ports", dec->get(dec, P_VIDEO_INIT, init));
  first_port = init[3];
  LOGD("[video] %u ports from %u", init[2], init[3]);
  for (u32 i = 0; i < 2; i++) {
    u32 *p = port[i];
    memset(p, 0, sizeof port[i]);
    p[0] = 0x60; p[2] = first_port + i;
    TRY("port settings", dec->get(dec, P_PORT, p));
    show_port("as it was", p);
    p[12] = (u32)w; p[13] = (u32)h;
    if (i) { p[14] = (u32)((w + 31) & ~31); p[15] = (u32)((h + 31) & ~31); p[20] = NV12; }
    TRY("port settings wanted", dec->set(dec, P_PORT, p));
  }
  u32 f[7] = { 0x1C, 0, first_port + 1, 0, 0, NV12, 0 };
  int e = dec->set(dec, P_FORMAT, f);
  LOGD("[video] output colour NV12: %x", e);
  unit[2] = first_port;
  e = dec->get(dec, P_STORE_UNIT, unit);
  if (!e) { unit[3] = 0; e = dec->set(dec, P_STORE_UNIT, unit); }
  LOGD("[video] whole pictures at a time: %x", e);
  for (u32 i = 0; i < 2; i++) { port[i][0] = 0x60; port[i][2] = first_port + i; TRY("port settings read back", dec->get(dec, P_PORT, port[i])); show_port("now", port[i]); }
  if (port[0][4] > MOST || port[1][4] > MOST || !port[0][4] || !port[1][4]) { LOGE("[video] a number of buffers that cannot be"); return 0; }

  if (go_to(STATE_IDLE, "idle")) return 0;
  for (u32 k = 0; k < 2; k++) for (u32 i = 0; i < port[k][4]; i++) {
    omx_buffer *b = 0;
    int r = dec->allocate(dec, &b, first_port + k, 0, port[k][6]);
    if (r || !b) { LOGE("[video] buffer %u of port %u: %x", i, first_port + k, r); return 0; }
    if (!i) LOGD("[video] buffers of port %u: header size %x version %x, %u bytes at %x", first_port + k, b->size, b->version, b->room, (u32)b->data);
    (k ? out_all : in_all)[i] = b;
    if (!k) { lock_in(&lk); in_free[in_put++ % MOST] = b; lock_out(&lk); }
  }
  if (!reached(STATE_IDLE, "idle")) return 0;
  if (go_to(STATE_RUN, "running") || !reached(STATE_RUN, "running")) return 0;
  lock_in(&lk); picture_mode = 1; lock_out(&lk);
  for (u32 i = 0; i < port[1][4]; i++) {
    int r = dec->fill(dec, out_all[i]);
    if (r) { LOGE("[video] giving output buffer %u: %x", i, r); return 0; }
  }
  LOG("[video] the decoder runs");
  return 1;
}

static omx_buffer *free_input(void)
{
  for (u32 t = GetTickCount(); GetTickCount() - t < 1000; ) {
    omx_buffer *b = 0;
    lock_in(&lk); if (in_got != in_put) b = in_free[in_got++ % MOST]; lock_out(&lk);
    if (b) return b;
    WaitForSingleObject(room, 50);
  }
  LOGE("[video] the decoder has not taken a picture for a second");
  return 0;
}

/* one picture, or the stream's settings and the picture after them: in pieces if it is larger than a buffer */
static int give(const u8 *a, u32 an, const u8 *b, u32 bn, u32 ts)
{
  u32 at = 0, all = an + bn;
  u64 us = (u64)ts * 1000u;
  while (at < all) {
    omx_buffer *q = free_input();
    if (!q) return 0;
    u32 n = 0;
    while (n < q->room && at < all) {
      const u8 *from = at < an ? a + at : b + (at - an);
      u32 k = at < an ? an - at : all - at;
      if (k > q->room - n) k = q->room - n;
      copy_fast(q->data + n, from, k);
      n += k; at += k;
    }
    q->filled = n; q->offset = 0; q->ticks = 0;
    q->time_lo = (u32)us; q->time_hi = (u32)(us >> 32);
    q->flags = at == all ? FLAG_END_OF_FRAME : 0;
    int e;
    for (int i = 0; (e = dec->empty(dec, q)) == TRY_LATER && i < 100; i++) Sleep(5);
    if (e) {
      LOGE("[video] the decoder does not take %u bytes: %x", n, e);
      lock_in(&lk); in_free[in_put++ % MOST] = q; lock_out(&lk);
      return 0;
    }
  }
  fed++; fed_bytes += all;
  return 1;
}

static int decode(const u8 *p, u32 n);

/* ---- the thread that feeds the decoder ---- */
static DWORD decoder(void *unused)
{
  static u8 config[1024 + H264_PADDING];
  u32 config_n = 0, config_all = 0;
  int seen = 0, open = 0, bad = 0, again = 0;
  (void)unused;
  touch_stack(16);
  for (;;) {
    WaitForSingleObject(work, 250);
    if (seen != asked) {
      seen = asked;
      shut();
      video_broken = 0;
      config_n = config_all = 0; open = 0; bad = 0;
      lock_in(&lk);
      if (!wanted) { newest = showing = -1; let_go_of(&next_one); slot_out = slot_in; }
      lock_out(&lk);
    }
    while (wanted && seen == asked) {
      u32 i, have;
      lock_in(&lk); have = slot_in - slot_out; i = slot_out % SLOTS; in_use = have ? i : SLOTS; lock_out(&lk);
      if (!have) break;
      if (!open) {
        lock_in(&lk); now = want; lock_out(&lk);
        open = open_decoder(now.w, now.h) ? 1 : -1;
        if (open < 0) { LOGE("[video] there will be no picture"); video_failed = 1; shut(); }
      }
      if (slot[i].config) {
        char h[200];
        LOG("[video] the stream's settings, %u bytes: %s", slot[i].n, hex_text(h, sizeof h, slot[i].p, slot[i].n, 48));
        if (slot[i].n <= sizeof config - H264_PADDING) { memcpy(config, slot[i].p, slot[i].n); memset(config + slot[i].n, 0, H264_PADDING); config_n = config_all = slot[i].n; } else LOGE("[video] settings too large");
      } else if (open > 0) {
        if (fed < 3 || slot[i].n > 200000) { char h[80]; LOGD("[video] picture %u, %u bytes, time %u: %s", fed, slot[i].n, slot[i].ts, hex_text(h, sizeof h, slot[i].p, slot[i].n, 16)); }
        if (soft) {
          if (config_n) decode(config, config_n);
          config_n = 0;
          if (decode(slot[i].p, slot[i].n)) again = 0;
          else { bad = 4; again = !again && key_in == pictures_in; }      /* a key picture that came when it had stopped is given to the new one too, once */
        } else if (give(config, config_n, slot[i].p, slot[i].n, slot[i].ts)) { config_n = 0; bad = 0; } else bad++;
        if (bad > 3 || broken > 20) {
          LOGE("[video] the decoder is started anew");
          shut(); open = 0; bad = 0; config_n = config_all;
          if (again) continue;
          video_broken = soft;
        }
      }
      lock_in(&lk); if (seen == asked) slot_out++; in_use = SLOTS; lock_out(&lk);
    }
  }
  return 0;
}

/* ---- the pictures are taken over ---- */
static int spot(u32 need)                              /* a free one, -1: no memory */
{
  int to = -1;
  lock_in(&lk);
  if (picture_room < need) {
    newest = showing = -1;
    for (int i = 0; i < PICTURES; i++) picture[i] = ihu_alloc(need);     /* the old ones are left: one may be on its way to the screen */
    picture_room = need;
    for (int i = 0; i < PICTURES; i++) if (!picture[i]) picture_room = 0;
    if (!picture_room) for (int i = 0; i < PICTURES; i++) { if (picture[i]) ihu_free(picture[i]); picture[i] = 0; }
  }
  if (picture_room) for (to = 0; to == newest || to == showing; to++) ;
  lock_out(&lk);
  if (to < 0) LOGE("[video] no memory for pictures");
  return to;
}

static void ready(int to, u32 w, u32 h, u32 row)
{
  lock_in(&lk);
  pic_row = (int)row; pic_w = (int)w; pic_h = (int)h; newest = to; is_fresh = 1;
  lock_out(&lk);
  video_pictures++;
}

/* ---- on the processor: ihu/h264 decodes two or three pictures at a time, each on a thread of its own ---- */
static u32 since[8];                                   /* when each went in */
static u32 waited, held_up;                            /* ms that pictures waited because all threads were at work, and how many did */

void *h264_event(void) { return CreateEventW(0, 0, 0, 0); }
void h264_set(void *event) { SetEvent(event); }
int h264_wait(void *event, int ms) { return WaitForSingleObject(event, (u32)ms) == 0; }
void h264_nap(int ms) { Sleep((u32)ms); }
static void (*work_of)(int);
static DWORD one_worker(void *k) { touch_stack(16); work_of((int)k); return 0; }
int h264_thread(void (*fn)(int), int k)                /* drawing goes first where there are not enough processors for all */
{
  work_of = fn;
  return (worker_is[k] = thread_start(k == 2 ? "decoding 3" : k ? "decoding 2" : "decoding 1", one_worker, (void *)k, H264_STACK, 251)) != 0;
}

static void look_for_cores(void)
{
  HANDLE dll = LoadLibraryW(L"coredll.dll"), me = (HANDLE)0x42;      /* GetCurrentProcess() */
  DWORD (*total)(void) = (void *)GetProcAddressW(dll, L"CeGetTotalProcessors");
  BOOL (*bound)(HANDLE, DWORD *) = (void *)GetProcAddressW(dll, L"CeGetProcessAffinity"), (*bind)(HANDLE, DWORD) = (void *)GetProcAddressW(dll, L"CeSetProcessAffinity");
  DWORD to = 0;
  which_core = (void *)GetProcAddressW(dll, L"GetCurrentProcessorNumber");
  idle_time = (void *)GetProcAddressW(dll, L"CeGetIdleTimeEx");
  cores = total ? total() : 2;                         /* unknown: two threads do no harm on one */
  int asked_it = bound && bound(me, &to);
  LOG("[video] processors: %u%s, this program is bound to %u (%s)", cores, total ? "" : " assumed", to, asked_it ? "0: to none" : "not known");
  if (asked_it && to && bind) LOG("[video] set free: %d", bind(me, 0));
}

static u32 idle_ms(u32 k) { DWORD v = 0; return idle_time && idle_time(k + 1, &v) ? v : ~0u; }      /* ~0: not known */

/* The picture is drawn from where the decoder has put it. The rows are longer than the picture is wide */
int h264_got(const h264_picture *p, unsigned tag, int k)
{
  if (p->w != now.cw || p->h != now.ch) { LOGE("[video] picture %u is %dx%d", tag >> 2, p->w, p->h); return -1; }
  h264_hold(p);
  got_now[k] = *p;
  if (which_core) __sync_fetch_and_or(&core_seen, 1u << (which_core() & 31));
  return k;
}

void h264_out(int got, int whole, unsigned tag)
{
  static u32 sum, most, count, first, idle[4], out_at, undrawn, gaps;      /* undrawn: how many a newer one replaced; gaps: ms from when those came out to the newer one, in all */
  u32 n = tag >> 2, t = GetTickCount();
  if (whole > 0 && got < 0) whole = -1;                /* not of the size that was expected */
  if (!(tag & 2)) return;                              /* settings alone: the decoder says that there is no picture in them */
  if (whole < 0) { LOGE("[video] picture %u cannot be shown", n); failed = n; video_broken = 1; }
  if (whole > 0 && tag & 1) { key_out = n; video_broken = 0; }
  if (whole <= 0 || failed >= key_out) {
    if (got >= 0) { lock_in(&lk); let_go_of(&got_now[got]); lock_out(&lk); }
    return;
  }
  const h264_picture *p = &got_now[got];
  lock_in(&lk);
  if (!ready_told) LOG("[video] the first picture has come out, brightness of its middle %u, rows of %d", p->y[p->y_row * (p->h / 2) + p->w / 2], p->y_row);
  if (next_one.of) { undrawn++; gaps += t - out_at; }
  out_at = t;
  let_go_of(&next_one);                                /* it was too late for the screen */
  if (wanted) next_one = *p; else let_go_of(&got_now[got]);
  got_now[got].of = 0;
  lock_out(&lk);
  video_pictures++;
  if (!ready_told) {
    HANDLE e;                                          /* the unit's decoder library makes an event of this name while it is at work */
    ready_told = 1;
    SetLastError(0);
    e = CreateEventW(0, 0, 0, L"AVCDECResEvent");
    int there = GetLastError() == 183;
    if (e) CloseHandle(e);
    LOG("[video] the unit's own decoder is %s", there ? "in use" : "free");
  }
  u32 took = t - since[n % 8];
  static u32 last;
  if (t - last > 5000) sum = most = count = undrawn = gaps = 0;          /* CarPlay was away */
  last = t;
  if (!count) { first = t; for (u32 k = 0; k < 4; k++) idle[k] = idle_ms(k); }
  sum += took; count++;
  if (took > most) most = took;
  if (count == 300) {
    char free[48] = "";
    for (u32 k = 0, o = 0; k < 4 && k < cores; k++) {
      u32 v = idle_ms(k);
      o += (u32)(v == ~0u || idle[k] == ~0u || t == first ? fmt(free + o, (int)(sizeof free - o), " ?") : fmt(free + o, (int)(sizeof free - o), " %u%%", (v - idle[k]) * 100 / (t - first)));
    }
    LOG("[video] decoding on the processor: 300 pictures in %u ms, %u ms from in to out on average, %u at most; %u had to wait for a free thread, %u ms in all; %u were never drawn, as the next came %u ms later on average; processors used %x, idle%s",
        t - first, sum / 300, most, held_up, waited, undrawn, undrawn ? gaps / undrawn : 0, core_seen, free);
    video_rate = t > first ? (int)(3000000u / (t - first)) : 0; video_took = (int)(sum / 300);
    sum = most = count = undrawn = gaps = 0; held_up = waited = core_seen = 0;
  }
}

/* A picture that is not whole is not shown, nor what comes after it, until the next key picture. 0: the decoder must be opened again */
static int decode(const u8 *p, u32 n)
{
  h264_info i;
  h264_look(&i, p, n);
  int key = i.types >> 5 & 1, picture_in = key || i.types >> 1 & 1;
  if (picture_in && !key && failed >= key_in) return 1;
  u32 t = GetTickCount(), me = ++pictures_in;
  if (key) key_in = me;
  since[me % 8] = t;
  int r = h264_give(p, (int)n, me << 2 | (u32)picture_in << 1 | (u32)key);
  t = GetTickCount() - t;
  if (t > 3) { held_up++; waited += t; }
  if (!r || h264_dead()) { LOGE("[video] the decoder has stopped"); return 0; }
  if (picture_in) { fed++; fed_bytes += n; }
  return 1;
}

/* ---- the thread that takes the pictures from the unit's decoder ---- */
static void keep(const omx_buffer *b)
{
  const u32 *p = port[1];
  u32 row = p[14], rows = p[15] ? p[15] : p[13], w = (u32)now.cw, h = (u32)now.ch, t = GetTickCount(), need;
  static u32 slow, most, sum, count, first, last;
  int to;
  if (t - last > 5000) count = sum = most = slow = 0;      /* CarPlay was away */
  last = t;
  if (!count) first = t;
  if (!row) row = (u32)((now.w + 31) & ~31);
  if (b->room && row * rows + row * h / 2 > b->room) { LOGE("[video] a picture smaller than it should be: %u bytes, row %u, rows %u", b->room, row, rows); return; }
  u32 to_row = (w + 3) & ~3u, n = (u32)now.x + to_row <= row ? to_row : w;      /* OpenGL wants whole words */
  need = to_row * h * 3 / 2;
  if ((to = spot(need)) < 0) return;
  const u8 *y = b->data + b->offset + row * (u32)now.y + (u32)now.x, *uv = b->data + b->offset + row * rows + row * (u32)(now.y / 2) + (u32)now.x;
  u8 *o = picture[to];
  for (u32 i = 0; i < h; i++, y += row, o += to_row) copy_fast(o, y, n);
  for (u32 i = 0; i < h / 2; i++, uv += row, o += to_row) copy_fast(o, uv, n);
  ready(to, w, h, to_row);
  t = GetTickCount() - t;
  if (t > most) most = t;
  sum += t;
  if (t > 15) slow++;
  if (++count == 300) { u32 all = GetTickCount() - first; video_rate = all ? (int)(3000000u / all) : 0; video_took = 0; LOGD("[video] taking a picture over: %u ms on average, %u at most, %u of 300 over 15 ms", sum / 300, most, slow); count = sum = most = slow = 0; }
}

static DWORD taker(void *unused)
{
  (void)unused;
  touch_stack(8);
  for (;;) {
    WaitForSingleObject(filled_event, 250);
    for (;;) {
      omx_buffer *b = 0;
      int run;
      lock_in(&lk); run = picture_mode; if (out_got != out_put) b = out_full[out_got++ % 64]; lock_out(&lk);
      if (!b) break;
      if (!run) continue;
      if (b->filled) {
        if (!ready_told) { ready_told = 1; LOG("[video] the first picture has come out: %u bytes, flags %x, brightness of its middle %u", b->filled, b->flags, b->data[b->offset + port[1][14] * (u32)(now.h / 2) + (u32)now.w / 2]); }
        broken = 0;                                    /* it copes */
        keep(b);
      } else LOGD("[video] an empty buffer has come out, flags %x", b->flags);
      b->filled = 0; b->offset = 0; b->flags = 0;
      int e = dec ? dec->fill(dec, b) : -1;
      if (e && picture_mode) LOGE("[video] giving an output buffer back: %x", e);
    }
  }
  return 0;
}

int video_take(video_picture *o)
{
  int there = 0;
  if (!work) return 0;
  lock_in(&lk);
  if (soft) {
    o->fresh = next_one.of != 0;
    if (o->fresh || !wanted) { let_go_of(&on_screen); on_screen = next_one; next_one.of = 0; }
    if (on_screen.of) { const h264_picture *p = &on_screen; o->y = p->y; o->u = p->u; o->v = p->v; o->row = p->y_row; o->uv_row = p->uv_row; o->w = p->w; o->h = p->h; there = 1; }
  } else if (newest >= 0) {
    o->fresh = is_fresh || showing != newest; is_fresh = 0; showing = newest;
    o->y = picture[newest]; o->u = o->y + pic_row * pic_h; o->v = 0; o->row = o->uv_row = pic_row; o->w = pic_w; o->h = pic_h; there = 1;
  }
  lock_out(&lk);
  return there;
}

static void threads(void)
{
  if (work) return;
  lock_init(&lk);
  room = CreateEventW(0, 0, 0, 0); state_event = CreateEventW(0, 0, 0, 0); filled_event = CreateEventW(0, 0, 0, 0); work = CreateEventW(0, 0, 0, 0);
  HANDLE own = LoadLibraryW(L"libomxr_core.dll");
  if (!own) { soft = 1; LOG("[video] the unit has no libomxr_core.dll: it is decoded on the processor"); look_for_cores(); }
  thread_start("decoder", decoder, 0, 256 * 1024, soft ? 251 : 246);      /* on the processor it takes long, and the unit's own threads go first */
  thread_start("pictures", taker, 0, 128 * 1024, 246);
}

void video_start(int w, int h, int x, int y, int cw, int ch)
{
  threads();
  lock_in(&lk);
  want.w = w; want.h = h; want.x = x; want.y = y; want.cw = cw; want.ch = ch;
  slot_out = slot_in; slots_full = 0; video_failed = video_broken = 0; wanted = 1; asked++;
  lock_out(&lk);
  SetEvent(work);
}

void video_stop(void)
{
  if (!work) return;
  lock_in(&lk); wanted = 0; asked++; lock_out(&lk);
  SetEvent(work);
}
