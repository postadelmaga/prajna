/* prajna_engine.c — out-of-process WPE WebKit engine for the Prajna plasmoid.
 *
 * Speaks the Zurf engine protocol (engine_proto.h) on fd 3 and publishes
 * frames into a double-buffered BGRA shm slot. Derived from Zurf's
 * engine_wpe_main.c, ported from libwpe/wpebackend-fdo to the WPE Platform
 * API (WPEWebKit >= 2.48), which is what current distributions ship.
 *
 * With a host on the same GPU (--dmabuf-device) frames travel as dma-bufs,
 * see publish_dmabuf(). Otherwise they travel as pixels: our WPEDisplay
 * advertises no DRM device and no EGL display, so WebKit hands ZView::render_buffer WPEBufferSHM buffers
 * (read back from its compositor) that are copied into the shm slot. The web
 * process paints and composites with Skia either on the integrated GPU
 * (--gpu: a surfaceless EGL context on its render node) or on the CPU with
 * Mesa's software rasterizer; see configure_gpu().
 *
 * Everything runs on the GLib main loop: the control fd is a GSource and
 * WebKit callbacks fire on the same thread, so no locking is needed.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <glib.h>
#include <wpe/webkit.h>
#include <wpe/wpe-platform.h>

#include "activity_js.h"
#include "clear_background_js.h"
#include "drop_files_js.h"
#include "engine_proto.h"

#define MAX_TABS 16
#define MAX_PENDING 64

/* ------------------------------------------------------------------------ */
/* global state                                                             */

typedef struct tab {
  int id;
  int opener_id;
  int flags; /* ZURF_TAB_* */
  char *pending_url; /* background tab not loaded yet: load when shown */
  WebKitWebView *view;
  WPEView *wview;
  /* page activity (activity.js) */
  int draft, answering, got_text;
  int state; /* ZURF_STATE_* last reported */
  gint64 answer_since_us;
  guint quiet_source;
} tab_t;

typedef struct pending {
  int id;
  GObject *obj; /* WebKitFileChooserRequest / WebKitPermissionRequest */
} pending_t;

typedef struct dialog {
  int id;
  tab_t *tab;
  WebKitScriptDialog *dlg;
} dialog_t;

typedef struct download {
  int id;
  WebKitDownload *dl;
  char *path;
  gint64 last_report_us;
  int failed;
} download_t;

static zurf_shm_header *g_shm;
static uint8_t *g_shm_pixels;
static int g_ctl = 3;
static int g_width = 1000, g_height = 700; /* logical */
static double g_scale = 1.0;
static int g_frame_events;
/* Frame pacing. Every frame costs WebKit a composite + readback, so a panel
 * widget defaults to 30 fps (--max-fps). While the user interacts (keys,
 * clicks and drags, scrolling, resizing) the cap is lifted to BOOST_FPS for
 * BOOST_WINDOW_US after the last input event, so typed characters and
 * scrolled content show up sooner; streaming answers and page animations
 * alone keep the configured rate. Pacing only delays frames WebKit has
 * already decided to draw: a static page produces none at any rate. */
static gint64 g_frame_interval_us = 1000000 / 30;
#define BOOST_FPS 60
#define BOOST_WINDOW_US (300 * 1000)
static gint64 g_boost_until_us;
static int g_visible = 1;
static int g_focused;
static GMainLoop *g_loop;

static WPEDisplay *g_display;
static WebKitNetworkSession *g_session;
static WebKitSettings *g_settings;
static WebKitWebContext *g_context;
static tab_t *g_tabs[MAX_TABS];
static tab_t *g_active;
static int g_next_tab_id = 1;

static dialog_t g_dialogs[MAX_PENDING];
static double g_zoom = 1.0;
static pending_t g_pending[MAX_PENDING];
static int g_next_req_id = 1;

static GPtrArray *g_downloads;
static int g_next_dl_id = 1;
static char *g_download_dir;
static int g_popups_as_tabs = 1;
static int g_links_as_tabs = 0; /* target=_blank / middle-click → new tab */

static double g_ptr_x, g_ptr_y;
static int g_ptr_inside;
static guint g_press_count;

static int g_clip_from_host; /* guard: don't echo host clipboard back */

static char *g_find_text;

/* ------------------------------------------------------------------------ */
/* control-plane send                                                       */

static int write_all(int fd, const void *buf, size_t n) {
  const uint8_t *p = buf;
  while (n > 0) {
    ssize_t r = write(fd, p, n);
    if (r < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    p += r;
    n -= (size_t)r;
  }
  return 0;
}

/* One message with file descriptors attached to its first byte. */
static int send_event_fds(uint8_t op, const void *payload, uint32_t len, const int *fds, int n_fds) {
  zurf_msg_header h = {.len = len, .op = op};
  union {
    char buf[CMSG_SPACE(sizeof(int) * 4)];
    struct cmsghdr align;
  } ctl;
  memset(&ctl, 0, sizeof(ctl));
  struct iovec iov = {&h, sizeof(h)};
  struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl.buf,
                     .msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)n_fds)};
  struct cmsghdr *c = CMSG_FIRSTHDR(&m);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)n_fds);
  memcpy(CMSG_DATA(c), fds, sizeof(int) * (size_t)n_fds);
  ssize_t r;
  do
    r = sendmsg(g_ctl, &m, 0);
  while (r < 0 && errno == EINTR);
  if (r <= 0 || (r < (ssize_t)sizeof(h) && write_all(g_ctl, (char *)&h + r, sizeof(h) - (size_t)r) != 0))
    return -1;
  return write_all(g_ctl, payload, len);
}

static void send_event(uint8_t op, const void *payload, uint32_t len) {
  zurf_msg_header h = {.len = len, .op = op};
  if (write_all(g_ctl, &h, sizeof(h)) == 0 && len > 0)
    (void)!write_all(g_ctl, payload, len);
}

/* Build a payload from n i32 values followed by raw bytes. */
static void send_ints_bytes(uint8_t op, const int32_t *ints, int n, const void *bytes,
                            size_t blen) {
  size_t len = (size_t)n * 4 + blen;
  uint8_t *buf = g_malloc(len ? len : 1);
  if (n)
    memcpy(buf, ints, (size_t)n * 4);
  if (blen)
    memcpy(buf + (size_t)n * 4, bytes, blen);
  send_event(op, buf, (uint32_t)len);
  g_free(buf);
}

static void send_tab_str(uint8_t op, int id, const char *s) {
  int32_t v = id;
  send_ints_bytes(op, &v, 1, s, s ? strlen(s) : 0);
}

static void send_str(uint8_t op, const char *s) {
  send_event(op, s, s ? (uint32_t)strlen(s) : 0);
}

/* ------------------------------------------------------------------------ */
/* frame plane                                                              */

typedef struct rect {
  int x, y, w, h;
} rect_t;

static int rect_empty(rect_t r) { return r.w <= 0 || r.h <= 0; }

static rect_t rect_union(rect_t a, rect_t b) {
  if (rect_empty(a))
    return b;
  if (rect_empty(b))
    return a;
  int x0 = MIN(a.x, b.x), y0 = MIN(a.y, b.y);
  int x1 = MAX(a.x + a.w, b.x + b.w), y1 = MAX(a.y + a.h, b.y + b.h);
  return (rect_t){x0, y0, x1 - x0, y1 - y0};
}

static rect_t rect_clip(rect_t r, int w, int h) {
  int x0 = MAX(r.x, 0), y0 = MAX(r.y, 0);
  int x1 = MIN(r.x + r.w, w), y1 = MIN(r.y + r.h, h);
  return (rect_t){x0, y0, MAX(0, x1 - x0), MAX(0, y1 - y0)};
}

/* Damage bookkeeping for the two slots. A slot is always kept as a COMPLETE
 * frame, so the host can copy it whole at any time; but bringing the stale
 * slot (two frames old) up to date only needs the damage of the last two
 * frames, which while typing or streaming text is a few percent of it. */
static int g_slot_w[2], g_slot_h[2];
static rect_t g_prev_damage;
static int g_force_full = 1;

/* The part of `r` where `src` (rows of `stride` bytes) differs from `prev`
 * (the published frame, rows of w * 4 bytes). WebKit's damage is per layer,
 * or missing (a whole frame): on chat sites a keystroke reports the whole
 * composer, or everything, while the pixels that changed are a few glyphs.
 * Comparing costs one read of both, much less than what a smaller rectangle
 * saves downstream (slot copy, host copy, texture upload); a real full
 * change is found at once (first and last rows differ). */
static rect_t changed_bbox(const uint8_t *src, int stride, const uint8_t *prev, int w, rect_t r) {
  const size_t row = (size_t)w * 4, off = (size_t)r.x * 4, len = (size_t)r.w * 4;
  int y0 = r.y, y1 = r.y + r.h - 1;
  while (y0 <= y1 && memcmp(src + (size_t)stride * (size_t)y0 + off, prev + row * (size_t)y0 + off, len) == 0)
    y0++;
  if (y0 > y1)
    return (rect_t){0, 0, 0, 0};
  while (y1 > y0 && memcmp(src + (size_t)stride * (size_t)y1 + off, prev + row * (size_t)y1 + off, len) == 0)
    y1--;
  /* columns: per row, only scan the part that could widen the box */
  int x0 = r.x + r.w, x1 = r.x - 1;
  for (int y = y0; y <= y1; y++) {
    const uint32_t *a = (const uint32_t *)(src + (size_t)stride * (size_t)y);
    const uint32_t *b = (const uint32_t *)(prev + row * (size_t)y);
    int x = r.x;
    while (x < x0 && a[x] == b[x])
      x++;
    x0 = x;
    x = r.x + r.w - 1;
    while (x > x1 && a[x] == b[x])
      x--;
    x1 = x;
  }
  return (rect_t){x0, y0, x1 - x0 + 1, y1 - y0 + 1};
}

static void publish_pixels(const uint8_t *src, int w, int h, int stride, rect_t damage) {
  if (!g_shm || w <= 0 || h <= 0)
    return;
  if (w > ZURF_SHM_MAX_W)
    w = ZURF_SHM_MAX_W;
  if (h > ZURF_SHM_MAX_H)
    h = ZURF_SHM_MAX_H;
  rect_t full = {0, 0, w, h};
  damage = g_force_full ? full : rect_clip(damage, w, h);

  uint32_t seq = __atomic_load_n(&g_shm->seq, __ATOMIC_RELAXED);
  int slot = (int)(((seq / 2) + 1) % 2), shown = 1 - slot;
  uint8_t *dst = g_shm_pixels + (size_t)slot * ZURF_SHM_SLOT_SIZE;
  size_t row = (size_t)w * 4;
  if (!g_force_full && g_slot_w[shown] == w && g_slot_h[shown] == h && !rect_empty(damage) && stride % 4 == 0) {
    damage = changed_bbox(src, stride, g_shm_pixels + (size_t)shown * ZURF_SHM_SLOT_SIZE, w, damage);
    if (rect_empty(damage))
      return; /* the same pixels as the published frame: nothing to show */
  }

  rect_t copy = (g_slot_w[slot] == w && g_slot_h[slot] == h) ? rect_union(damage, g_prev_damage) : full;
  copy = rect_clip(copy, w, h);
  if (copy.w == w && (size_t)stride == row) {
    memcpy(dst + row * (size_t)copy.y, src + row * (size_t)copy.y, row * (size_t)copy.h);
  } else {
    size_t off = (size_t)copy.x * 4, len = (size_t)copy.w * 4;
    for (int y = copy.y; y < copy.y + copy.h; y++)
      memcpy(dst + row * (size_t)y + off, src + (size_t)stride * (size_t)y + off, len);
  }
  g_slot_w[slot] = w;
  g_slot_h[slot] = h;
  g_prev_damage = damage;
  g_force_full = 0;

  __atomic_store_n(&g_shm->seq, seq | 1u, __ATOMIC_RELEASE);
  __atomic_thread_fence(__ATOMIC_RELEASE);
  g_shm->width = (uint32_t)w;
  g_shm->height = (uint32_t)h;
  __atomic_store_n(&g_shm->seq, (seq | 1u) + 1u, __ATOMIC_RELEASE);
  if (g_frame_events) {
    int32_t d[4] = {damage.x, damage.y, damage.w, damage.h};
    send_event(ZURF_EV_FRAME, d, sizeof(d));
  }
}

/* Hidden for SLOT_RELEASE_DELAY_S: the pages of the slot that is NOT
 * published go back to the system (the shm file lives on tmpfs: 8.6 MB for
 * a 600x900 popup at 200%, up to 35 MB at 4K). The published slot stays: the
 * host may need a complete frame at any time (a rebuilt texture) and WebKit
 * doesn't repaint an unchanged page when it is shown again. The next publish
 * refills the released slot whole (its size is forgotten), while the damage
 * reported stays WebKit's. The host only ever reads the published slot, and
 * the seqlock covers a publish racing with its copy. */
#define SLOT_RELEASE_DELAY_S 10
static guint g_release_source;

static gboolean release_slots(gpointer data) {
  (void)data;
  g_release_source = 0;
  if (!g_shm || g_visible)
    return G_SOURCE_REMOVE;
  uint32_t seq = __atomic_load_n(&g_shm->seq, __ATOMIC_RELAXED);
  int slot = (int)(((seq / 2) + 1) % 2); /* the one publish_pixels writes next */
  if (g_slot_w[slot] == 0)
    return G_SOURCE_REMOVE; /* never written or already released */
  uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
  uintptr_t begin = (uintptr_t)(g_shm_pixels + (size_t)slot * ZURF_SHM_SLOT_SIZE);
  uintptr_t end = begin + ZURF_SHM_SLOT_SIZE;
  begin = (begin + page - 1) / page * page;
  end = end / page * page;
  g_slot_w[slot] = g_slot_h[slot] = 0;
  if (end > begin && madvise((void *)begin, end - begin, MADV_REMOVE) != 0)
    g_warning("releasing a frame slot: %s", g_strerror(errno));
  return G_SOURCE_REMOVE;
}

static void slots_visibility_changed(void) {
  if (g_release_source) {
    g_source_remove(g_release_source);
    g_release_source = 0;
  }
  if (!g_visible) {
    const char *env = g_getenv("PRAJNA_SLOT_RELEASE_DELAY_S"); /* tests */
    guint delay = env && atoi(env) > 0 ? (guint)atoi(env) : SLOT_RELEASE_DELAY_S;
    g_release_source = g_timeout_add_seconds(delay, release_slots, NULL);
  }
}

/* Bounding box of WebKit's damage (device pixels); none = whole frame. */
static rect_t damage_bbox(const WPERectangle *damage, guint n, int w, int h) {
  if (!damage || n == 0)
    return (rect_t){0, 0, w, h};
  rect_t r = {0, 0, 0, 0};
  for (guint i = 0; i < n; i++)
    r = rect_union(r, (rect_t){damage[i].x, damage[i].y, damage[i].width, damage[i].height});
  return r;
}

/* ---- dma-buf frames ---- */

static char *g_dmabuf_device; /* render node shared with the host, or NULL */
static char **g_dmabuf_modifiers;
static int g_next_buffer_id = 1;

/* a buffer the host may still be showing */
typedef struct held {
  int id;
  WPEView *view;
  WPEBuffer *buffer;
} held_t;
static GArray *g_held;

static void buffer_gone(gpointer id) {
  int32_t v = (int32_t)(intptr_t)id;
  send_event(ZURF_EV_DMABUF_GONE, &v, 4);
}

/* Hands the buffer itself to the host. It goes back to WebKit when the host
 * says it shows another one (ZURF_OP_DMABUF_RELEASE). */
static gboolean publish_dmabuf(WPEView *view, WPEBuffer *buffer) {
  WPEBufferDMABuf *b = WPE_BUFFER_DMA_BUF(buffer);
  int32_t id = (int32_t)(intptr_t)g_object_get_data(G_OBJECT(buffer), "prajna-id");
  if (!id) {
    const guint32 n = wpe_buffer_dma_buf_get_n_planes(b);
    if (n < 1 || n > 4)
      return FALSE;
    struct {
      int32_t head[5];
      uint64_t modifier;
      uint32_t planes[8];
    } __attribute__((packed)) msg;
    int fds[4];
    id = g_next_buffer_id++;
    msg.head[0] = id;
    msg.head[1] = wpe_buffer_get_width(buffer);
    msg.head[2] = wpe_buffer_get_height(buffer);
    msg.head[3] = (int32_t)wpe_buffer_dma_buf_get_format(b);
    msg.head[4] = (int32_t)n;
    msg.modifier = wpe_buffer_dma_buf_get_modifier(b);
    for (guint32 i = 0; i < n; i++) {
      fds[i] = wpe_buffer_dma_buf_get_fd(b, i);
      msg.planes[2 * i] = wpe_buffer_dma_buf_get_offset(b, i);
      msg.planes[2 * i + 1] = wpe_buffer_dma_buf_get_stride(b, i);
    }
    if (send_event_fds(ZURF_EV_DMABUF, &msg, (uint32_t)(28 + 8 * n), fds, (int)n) != 0)
      return FALSE;
    g_object_set_data_full(G_OBJECT(buffer), "prajna-id", (gpointer)(intptr_t)id, buffer_gone);
  }
  held_t h = {id, g_object_ref(view), g_object_ref(buffer)};
  if (!g_held)
    g_held = g_array_new(FALSE, FALSE, sizeof(held_t));
  g_array_append_val(g_held, h);
  send_event(ZURF_EV_DMABUF_FRAME, &id, 4);
  return TRUE;
}

static gboolean dmabuf_held(WPEBuffer *buffer) {
  for (guint i = 0; g_held && i < g_held->len; i++)
    if (g_array_index(g_held, held_t, i).buffer == buffer)
      return TRUE;
  return FALSE;
}

static void op_dmabuf_release(int id) {
  for (guint i = 0; g_held && i < g_held->len; i++) {
    held_t h = g_array_index(g_held, held_t, i);
    if (h.id != id)
      continue;
    g_array_remove_index(g_held, i);
    wpe_view_buffer_released(h.view, h.buffer);
    g_object_unref(h.buffer);
    g_object_unref(h.view);
    return;
  }
}

static void publish_buffer(WPEBuffer *buffer, const WPERectangle *damage, guint n_damage) {
  int w = wpe_buffer_get_width(buffer);
  int h = wpe_buffer_get_height(buffer);
  rect_t dmg = damage_bbox(damage, n_damage, w, h);
  if (WPE_IS_BUFFER_SHM(buffer)) {
    GBytes *data = wpe_buffer_shm_get_data(WPE_BUFFER_SHM(buffer));
    guint stride = wpe_buffer_shm_get_stride(WPE_BUFFER_SHM(buffer));
    gsize size = 0;
    const uint8_t *px = g_bytes_get_data(data, &size);
    if (px && size >= (gsize)stride * (gsize)h)
      publish_pixels(px, w, h, (int)stride, dmg);
    return;
  }
  /* Not expected (we advertise no DRM device), but stay correct. */
  GError *err = NULL;
  GBytes *px = wpe_buffer_import_to_pixels(buffer, &err);
  if (px) {
    gsize size = 0;
    const uint8_t *p = g_bytes_get_data(px, &size);
    if (size >= (gsize)w * 4 * (gsize)h)
      publish_pixels(p, w, h, w * 4, dmg);
  } else if (err) {
    g_warning("import_to_pixels: %s", err->message);
    g_error_free(err);
  }
}

/* ------------------------------------------------------------------------ */
/* WPE Platform glue: ZScreen, ZToplevel, ZView, ZClipboard, ZDisplay       */

/* --- screen --- */
#define Z_TYPE_SCREEN (z_screen_get_type())
G_DECLARE_FINAL_TYPE(ZScreen, z_screen, Z, SCREEN, WPEScreen)
struct _ZScreen {
  WPEScreen parent;
};
G_DEFINE_FINAL_TYPE(ZScreen, z_screen, WPE_TYPE_SCREEN)
static void z_screen_init(ZScreen *s) { (void)s; }
static void z_screen_class_init(ZScreenClass *k) { (void)k; }

/* --- toplevel --- */
#define Z_TYPE_TOPLEVEL (z_toplevel_get_type())
G_DECLARE_FINAL_TYPE(ZToplevel, z_toplevel, Z, TOPLEVEL, WPEToplevel)
struct _ZToplevel {
  WPEToplevel parent;
};
G_DEFINE_FINAL_TYPE(ZToplevel, z_toplevel, WPE_TYPE_TOPLEVEL)

static WPEScreen *z_display_screen(void);

static void z_toplevel_set_title(WPEToplevel *t, const char *title) {
  (void)t;
  (void)title;
}
static WPEScreen *z_toplevel_get_screen(WPEToplevel *t) {
  (void)t;
  return z_display_screen();
}
static gboolean z_toplevel_resize(WPEToplevel *t, int w, int h) {
  wpe_toplevel_resized(t, w, h);
  return TRUE;
}
static gboolean z_toplevel_false_b(WPEToplevel *t, gboolean b) {
  (void)t;
  (void)b;
  return FALSE;
}
static gboolean z_toplevel_false(WPEToplevel *t) {
  (void)t;
  return FALSE;
}
static void z_toplevel_init(ZToplevel *t) { (void)t; }
static void z_toplevel_class_init(ZToplevelClass *k) {
  WPEToplevelClass *tk = WPE_TOPLEVEL_CLASS(k);
  tk->set_title = z_toplevel_set_title;
  tk->get_screen = z_toplevel_get_screen;
  tk->resize = z_toplevel_resize;
  tk->set_fullscreen = z_toplevel_false_b;
  tk->set_maximized = z_toplevel_false_b;
  tk->set_minimized = z_toplevel_false;
}

/* --- view: the frame sink --- */
#define Z_TYPE_VIEW (z_view_get_type())
G_DECLARE_FINAL_TYPE(ZView, z_view, Z, VIEW, WPEView)
struct _ZView {
  WPEView parent;
  WPEBuffer *pending;   /* rendered, waiting for the vsync tick */
  guint tick_source;
  gint64 last_tick_us;
};
G_DEFINE_FINAL_TYPE(ZView, z_view, WPE_TYPE_VIEW)

static tab_t *tab_of_wview(WPEView *v);

static gint64 frame_interval_us(gint64 now) {
  if (now < g_boost_until_us && g_frame_interval_us > 1000000 / BOOST_FPS)
    return 1000000 / BOOST_FPS;
  return g_frame_interval_us;
}

static guint tick_delay_ms(ZView *zv, gint64 now) {
  gint64 elapsed = now - zv->last_tick_us, interval = frame_interval_us(now);
  return elapsed >= interval ? 0 : (guint)((interval - elapsed) / 1000);
}

/* Emulated vsync: WebKit renders the next frame only after buffer_rendered,
 * so pacing here caps the frame rate (see g_frame_interval_us) and lets the
 * engine idle when nothing changes. The buffer is released right away — its
 * pixels already live in the shm slot. */
static gboolean z_view_tick(gpointer data) {
  ZView *zv = data;
  zv->tick_source = 0;
  zv->last_tick_us = g_get_monotonic_time();
  WPEBuffer *b = zv->pending;
  zv->pending = NULL;
  if (b) {
    wpe_view_buffer_rendered(WPE_VIEW(zv), b);
    if (!dmabuf_held(b))
      wpe_view_buffer_released(WPE_VIEW(zv), b);
    g_object_unref(b);
  }
  return G_SOURCE_REMOVE;
}

static gboolean z_view_render_buffer(WPEView *view, WPEBuffer *buffer,
                                     const WPERectangle *damage, guint n_damage,
                                     GError **error) {
  (void)error;
  ZView *zv = Z_VIEW(view);
  tab_t *tab = tab_of_wview(view);
  if (tab && tab == g_active && !(WPE_IS_BUFFER_DMA_BUF(buffer) && publish_dmabuf(view, buffer)))
    publish_buffer(buffer, damage, n_damage);

  if (zv->pending) { /* shouldn't happen, but never leak a buffer */
    wpe_view_buffer_rendered(view, zv->pending);
    if (!dmabuf_held(zv->pending))
      wpe_view_buffer_released(view, zv->pending);
    g_object_unref(zv->pending);
  }
  zv->pending = g_object_ref(buffer);
  if (!zv->tick_source)
    zv->tick_source = g_timeout_add(tick_delay_ms(zv, g_get_monotonic_time()), z_view_tick, zv);
  return TRUE;
}

/* Input arrived: lift the frame cap for a while. A frame already waiting
 * for its tick at the ordinary rate is let through at the boosted one. */
static void input_boost(WPEView *view) {
  gint64 now = g_get_monotonic_time();
  gboolean was_boosted = now < g_boost_until_us;
  g_boost_until_us = now + BOOST_WINDOW_US;
  if (was_boosted || !view || !Z_IS_VIEW(view))
    return;
  ZView *zv = Z_VIEW(view);
  if (zv->tick_source) {
    g_source_remove(zv->tick_source);
    zv->tick_source = g_timeout_add(tick_delay_ms(zv, now), z_view_tick, zv);
  }
}

static void z_view_set_cursor_from_name(WPEView *view, const char *name) {
  tab_t *tab = tab_of_wview(view);
  if (tab && tab == g_active)
    send_str(ZURF_EV_CURSOR, name ? name : "default");
}

static void z_view_set_cursor_from_bytes(WPEView *view, GBytes *bytes, guint w, guint h,
                                         guint stride, guint hx, guint hy) {
  (void)bytes; (void)w; (void)h; (void)stride; (void)hx; (void)hy;
  tab_t *tab = tab_of_wview(view);
  if (tab && tab == g_active)
    send_str(ZURF_EV_CURSOR, "default"); /* custom bitmap cursors: not forwarded */
}

static gboolean z_view_can_be_mapped(WPEView *view) {
  (void)view;
  return TRUE;
}

static void z_view_dispose(GObject *obj) {
  ZView *zv = Z_VIEW(obj);
  if (zv->tick_source) {
    g_source_remove(zv->tick_source);
    zv->tick_source = 0;
  }
  g_clear_object(&zv->pending);
  G_OBJECT_CLASS(z_view_parent_class)->dispose(obj);
}

static void z_view_init(ZView *v) { (void)v; }
static void z_view_class_init(ZViewClass *k) {
  G_OBJECT_CLASS(k)->dispose = z_view_dispose;
  WPEViewClass *vk = WPE_VIEW_CLASS(k);
  vk->render_buffer = z_view_render_buffer;
  vk->set_cursor_from_name = z_view_set_cursor_from_name;
  vk->set_cursor_from_bytes = z_view_set_cursor_from_bytes;
  vk->can_be_mapped = z_view_can_be_mapped;
}

/* --- clipboard: in-memory, mirrored with the host --- */
#define Z_TYPE_CLIPBOARD (z_clipboard_get_type())
G_DECLARE_FINAL_TYPE(ZClipboard, z_clipboard, Z, CLIPBOARD, WPEClipboard)
struct _ZClipboard {
  WPEClipboard parent;
};
G_DEFINE_FINAL_TYPE(ZClipboard, z_clipboard, WPE_TYPE_CLIPBOARD)

static void blob_append(GByteArray *blob, const char *mime, const void *data, gsize len) {
  uint32_t ml = (uint32_t)strlen(mime), dl = (uint32_t)len;
  g_byte_array_append(blob, (const guint8 *)&ml, 4);
  g_byte_array_append(blob, (const guint8 *)mime, ml);
  g_byte_array_append(blob, (const guint8 *)&dl, 4);
  if (len)
    g_byte_array_append(blob, data, dl);
}

static int is_text_mime(const char *m) {
  return g_str_has_prefix(m, "text/plain") || strcmp(m, "UTF8_STRING") == 0 ||
         strcmp(m, "STRING") == 0 || strcmp(m, "TEXT") == 0;
}

static void z_clipboard_changed(WPEClipboard *cb, GPtrArray *formats, gboolean is_local,
                                WPEClipboardContent *content) {
  WPE_CLIPBOARD_CLASS(z_clipboard_parent_class)->changed(cb, formats, is_local, content);
  if (g_clip_from_host || !content || !formats)
    return;
  GByteArray *blob = g_byte_array_new();
  int have_text = 0;
  for (guint i = 0; i < formats->len; i++) {
    const char *mime = g_ptr_array_index(formats, i);
    if (!mime)
      continue;
    if (is_text_mime(mime)) {
      if (have_text)
        continue;
      const char *t = wpe_clipboard_content_get_text(content);
      if (t) {
        blob_append(blob, "text/plain;charset=utf-8", t, strlen(t));
        have_text = 1;
      }
    } else {
      GBytes *b = wpe_clipboard_content_get_bytes(content, mime);
      if (b) {
        gsize n = 0;
        const void *d = g_bytes_get_data(b, &n);
        blob_append(blob, mime, d, n);
      }
    }
  }
  if (blob->len)
    send_event(ZURF_EV_CLIPBOARD_SET, blob->data, blob->len);
  g_byte_array_unref(blob);
}

static void z_clipboard_init(ZClipboard *c) { (void)c; }
static void z_clipboard_class_init(ZClipboardClass *k) {
  WPE_CLIPBOARD_CLASS(k)->changed = z_clipboard_changed;
}

/* --- input method: the host's, relayed over the control plane --- */
#define Z_TYPE_IME (z_ime_get_type())
G_DECLARE_FINAL_TYPE(ZIme, z_ime, Z, IME, WPEInputMethodContext)
struct _ZIme {
  WPEInputMethodContext parent;
  char *preedit;
  guint cursor;
};
G_DEFINE_FINAL_TYPE(ZIme, z_ime, WPE_TYPE_INPUT_METHOD_CONTEXT)
static ZIme *g_ime; /* of the focused text field, else NULL */

static void z_ime_get_preedit(WPEInputMethodContext *c, char **text, GList **underlines, guint *cursor) {
  ZIme *z = Z_IME(c);
  const char *t = z->preedit ? z->preedit : "";
  if (text)
    *text = g_strdup(t);
  if (underlines)
    *underlines = t[0] ? g_list_append(NULL, wpe_input_method_underline_new(0, (guint)g_utf8_strlen(t, -1))) : NULL;
  if (cursor)
    *cursor = z->cursor;
}
static void z_ime_set_preedit(ZIme *z, const char *text, guint cursor) {
  const gboolean was = z->preedit != NULL, is = text && text[0];
  if (!was && !is)
    return;
  g_free(z->preedit);
  z->preedit = is ? g_strdup(text) : NULL;
  z->cursor = is ? cursor : 0;
  if (!was)
    g_signal_emit_by_name(z, "preedit-started");
  g_signal_emit_by_name(z, "preedit-changed");
  if (!is)
    g_signal_emit_by_name(z, "preedit-finished");
}
static void z_ime_focus_in(WPEInputMethodContext *c) { g_ime = Z_IME(c); }
static void z_ime_focus_out(WPEInputMethodContext *c) {
  if (g_ime == Z_IME(c))
    g_ime = NULL;
}
static void z_ime_reset(WPEInputMethodContext *c) {
  ZIme *z = Z_IME(c);
  g_clear_pointer(&z->preedit, g_free);
  z->cursor = 0;
}
static void z_ime_cursor_area(WPEInputMethodContext *c, int x, int y, int w, int h) {
  (void)c;
  int32_t v[4] = {x, y, w, h};
  send_event(ZURF_EV_IME_CURSOR, v, sizeof(v));
}
static void z_ime_finalize(GObject *o) {
  ZIme *z = Z_IME(o);
  if (g_ime == z)
    g_ime = NULL;
  g_free(z->preedit);
  G_OBJECT_CLASS(z_ime_parent_class)->finalize(o);
}
static void z_ime_init(ZIme *z) { (void)z; }
static void z_ime_class_init(ZImeClass *k) {
  G_OBJECT_CLASS(k)->finalize = z_ime_finalize;
  WPEInputMethodContextClass *ik = WPE_INPUT_METHOD_CONTEXT_CLASS(k);
  ik->get_preedit_string = z_ime_get_preedit;
  ik->focus_in = z_ime_focus_in;
  ik->focus_out = z_ime_focus_out;
  ik->reset = z_ime_reset;
  ik->set_cursor_area = z_ime_cursor_area;
}

/* --- display --- */
#define Z_TYPE_DISPLAY (z_display_get_type())
G_DECLARE_FINAL_TYPE(ZDisplay, z_display, Z, DISPLAY, WPEDisplay)
struct _ZDisplay {
  WPEDisplay parent;
  WPEKeymap *keymap;
  WPEClipboard *clipboard;
  WPEScreen *screen;
  WPEDRMDevice *drm_device;   /* only with dma-buf frames */
  WPEBufferFormats *formats;
};
G_DEFINE_FINAL_TYPE(ZDisplay, z_display, WPE_TYPE_DISPLAY)

static WPEScreen *z_display_screen(void) {
  return g_display ? Z_DISPLAY(g_display)->screen : NULL;
}

static gboolean z_display_connect(WPEDisplay *d, GError **error) {
  (void)error;
  ZDisplay *zd = Z_DISPLAY(d);
  zd->keymap = wpe_keymap_xkb_new();
  zd->clipboard = g_object_new(Z_TYPE_CLIPBOARD, "display", d, NULL);
  zd->screen = g_object_new(Z_TYPE_SCREEN, "id", 1, NULL);
  wpe_screen_set_position(zd->screen, 0, 0);
  wpe_screen_set_size(zd->screen, 2560, 1600);
  wpe_screen_set_physical_size(zd->screen, 600, 340);
  wpe_screen_set_scale(zd->screen, g_scale);
  wpe_screen_set_refresh_rate(zd->screen, 60000);
  return TRUE;
}

static WPEView *z_display_create_view(WPEDisplay *d) {
  return g_object_new(Z_TYPE_VIEW, "display", d, NULL);
}

static WPEToplevel *z_display_create_toplevel(WPEDisplay *d, guint max_views) {
  WPEToplevel *t = g_object_new(Z_TYPE_TOPLEVEL, "display", d, "max-views", max_views, NULL);
  wpe_toplevel_resized(t, g_width, g_height);
  wpe_toplevel_scale_changed(t, g_scale);
  wpe_toplevel_state_changed(t, WPE_TOPLEVEL_STATE_ACTIVE);
  return t;
}

static gpointer z_display_get_egl_display(WPEDisplay *d, GError **error) {
  (void)d;
  g_set_error_literal(error, WPE_DISPLAY_ERROR, WPE_DISPLAY_ERROR_NOT_SUPPORTED,
                      "software rendering only");
  return NULL;
}

static WPEKeymap *z_display_get_keymap(WPEDisplay *d) { return Z_DISPLAY(d)->keymap; }
static WPEClipboard *z_display_get_clipboard(WPEDisplay *d) { return Z_DISPLAY(d)->clipboard; }
static WPEBufferFormats *z_display_get_formats(WPEDisplay *d) {
  if (!g_dmabuf_device)
    return NULL;
  ZDisplay *zd = Z_DISPLAY(d);
  if (!zd->formats) {
    WPEDRMDevice *dev = wpe_display_get_drm_device(d);
    WPEBufferFormatsBuilder *b = wpe_buffer_formats_builder_new(dev);
    wpe_buffer_formats_builder_append_group(b, dev, WPE_BUFFER_FORMAT_USAGE_RENDERING);
    for (int i = 0; g_dmabuf_modifiers[i]; i++)
      wpe_buffer_formats_builder_append_format(b, 0x34325241 /* DRM_FORMAT_ARGB8888 */,
                                               g_ascii_strtoull(g_dmabuf_modifiers[i], NULL, 16));
    zd->formats = wpe_buffer_formats_builder_end(b);
  }
  return zd->formats;
}
static guint z_display_get_n_screens(WPEDisplay *d) {
  (void)d;
  return 1;
}
static WPEScreen *z_display_get_screen(WPEDisplay *d, guint i) {
  return i == 0 ? Z_DISPLAY(d)->screen : NULL;
}
static WPEDRMDevice *z_display_get_drm_device(WPEDisplay *d) {
  ZDisplay *zd = Z_DISPLAY(d);
  if (g_dmabuf_device && !zd->drm_device)
    zd->drm_device = wpe_drm_device_new(NULL, g_dmabuf_device);
  return zd->drm_device;
}

static WPEInputMethodContext *z_display_create_ime(WPEDisplay *d, WPEView *view) {
  (void)d;
  return g_object_new(Z_TYPE_IME, "view", view, NULL);
}

static void z_display_init(ZDisplay *d) { (void)d; }
static void z_display_class_init(ZDisplayClass *k) {
  WPEDisplayClass *dk = WPE_DISPLAY_CLASS(k);
  dk->connect = z_display_connect;
  dk->create_view = z_display_create_view;
  dk->create_toplevel = z_display_create_toplevel;
  dk->get_egl_display = z_display_get_egl_display;
  dk->get_keymap = z_display_get_keymap;
  dk->get_clipboard = z_display_get_clipboard;
  dk->get_preferred_buffer_formats = z_display_get_formats;
  dk->get_n_screens = z_display_get_n_screens;
  dk->get_screen = z_display_get_screen;
  dk->get_drm_device = z_display_get_drm_device;
  dk->create_input_method_context = z_display_create_ime;
}

/* ------------------------------------------------------------------------ */
/* pending requests (file chooser, permissions)                             */

static int pending_add(GObject *obj) {
  for (int i = 0; i < MAX_PENDING; i++) {
    if (!g_pending[i].obj) {
      g_pending[i].id = g_next_req_id++;
      g_pending[i].obj = g_object_ref(obj);
      return g_pending[i].id;
    }
  }
  return -1;
}

static GObject *pending_take(int id) {
  for (int i = 0; i < MAX_PENDING; i++) {
    if (g_pending[i].obj && g_pending[i].id == id) {
      GObject *o = g_pending[i].obj;
      g_pending[i].obj = NULL;
      return o;
    }
  }
  return NULL;
}

/* Answers and forgets a script dialog. */
static void dialog_finish(dialog_t *d, int accept, const char *text) {
  switch (webkit_script_dialog_get_dialog_type(d->dlg)) {
  case WEBKIT_SCRIPT_DIALOG_CONFIRM:
    webkit_script_dialog_confirm_set_confirmed(d->dlg, accept);
    break;
  case WEBKIT_SCRIPT_DIALOG_PROMPT:
    if (accept)
      webkit_script_dialog_prompt_set_text(d->dlg, text ? text : "");
    break;
  default:
    break;
  }
  webkit_script_dialog_close(d->dlg);
  webkit_script_dialog_unref(d->dlg);
  memset(d, 0, sizeof(*d));
}

static void dialogs_drop_tab(tab_t *tab) {
  for (int i = 0; i < MAX_PENDING; i++)
    if (g_dialogs[i].dlg && g_dialogs[i].tab == tab) {
      int32_t id = g_dialogs[i].id;
      dialog_finish(&g_dialogs[i], 0, NULL);
      send_event(ZURF_EV_REQUESTS_GONE, &id, 4);
    }
}

/* ------------------------------------------------------------------------ */
/* tabs                                                                     */

static tab_t *tab_of_wview(WPEView *v) {
  return v ? g_object_get_data(G_OBJECT(v), "prajna-tab") : NULL;
}

static tab_t *tab_find(int id) {
  for (int i = 0; i < MAX_TABS; i++)
    if (g_tabs[i] && g_tabs[i]->id == id)
      return g_tabs[i];
  return NULL;
}

static void send_load_state(tab_t *tab) {
  if (!tab || tab != g_active)
    return;
  int32_t v[4] = {
      (int32_t)(webkit_web_view_get_estimated_load_progress(tab->view) * 1000.0),
      webkit_web_view_is_loading(tab->view),
      webkit_web_view_can_go_back(tab->view),
      webkit_web_view_can_go_forward(tab->view),
  };
  send_event(ZURF_EV_LOAD_STATE, v, sizeof(v));
}

static void view_apply_geometry(tab_t *tab) {
  WPEToplevel *tl = wpe_view_get_toplevel(tab->wview);
  if (tl) {
    wpe_toplevel_resized(tl, g_width, g_height);
    wpe_toplevel_scale_changed(tl, g_scale);
  }
  wpe_view_resized(tab->wview, g_width, g_height);
}

static void tab_set_visible(tab_t *tab, int visible) {
  if (!tab)
    return;
  wpe_view_set_visible(tab->wview, visible);
  if (visible && g_focused)
    wpe_view_focus_in(tab->wview);
  else
    wpe_view_focus_out(tab->wview);
}

static void tab_activate(tab_t *tab) {
  if (g_active == tab)
    return;
  if (g_active && g_find_text) /* a search belongs to the page it was made in */
    webkit_find_controller_search_finish(webkit_web_view_get_find_controller(g_active->view));
  g_clear_pointer(&g_find_text, g_free);
  tab_set_visible(g_active, 0);
  g_active = tab;
  g_force_full = 1;
  if (tab) {
    tab_set_visible(tab, g_visible);
    tab->flags &= ~ZURF_TAB_BACKGROUND;
    if (tab->pending_url) {
      char *u = tab->pending_url;
      tab->pending_url = NULL;
      webkit_web_view_load_uri(tab->view, u);
      g_free(u);
    }
    int32_t v[3] = {tab->id, tab->opener_id, tab->flags};
    send_event(ZURF_EV_TAB, v, sizeof(v)); /* "this tab is now active" */
    send_tab_str(ZURF_EV_TITLE, tab->id, webkit_web_view_get_title(tab->view));
    send_tab_str(ZURF_EV_URL, tab->id, webkit_web_view_get_uri(tab->view));
    send_load_state(tab);
  }
}

static tab_t *tab_register(WebKitWebView *view, int opener_id, int flags);
static void tab_free(gpointer p);
static void tab_apply_transparency(tab_t *tab);
static int g_transparent; /* see tab_apply_transparency */

/* ---- page activity ---- */

#define QUIET_S 4            /* no new text for this long: the answer is over */
#define NO_ANSWER_US (120 * G_USEC_PER_SEC)  /* nothing ever came */
#define MAX_ANSWER_US (1800 * G_USEC_PER_SEC)
#define WORLD "prajna"

static void tab_report_state(tab_t *tab) {
  int s = (tab->answering ? ZURF_STATE_ANSWERING : 0) | (tab->draft ? ZURF_STATE_DRAFT : 0);
  if (webkit_web_view_is_playing_audio(tab->view))
    s |= ZURF_STATE_AUDIO;
  if (webkit_web_view_get_microphone_capture_state(tab->view) == WEBKIT_MEDIA_CAPTURE_STATE_ACTIVE ||
      webkit_web_view_get_camera_capture_state(tab->view) == WEBKIT_MEDIA_CAPTURE_STATE_ACTIVE ||
      webkit_web_view_get_display_capture_state(tab->view) == WEBKIT_MEDIA_CAPTURE_STATE_ACTIVE)
    s |= ZURF_STATE_CAPTURE;
  if (s == tab->state)
    return;
  tab->state = s;
  int32_t v[2] = {tab->id, s};
  send_event(ZURF_EV_TAB_STATE, v, sizeof(v));
}

static void answer_end(tab_t *tab, int ready) {
  if (tab->quiet_source)
    g_source_remove(tab->quiet_source);
  tab->quiet_source = 0;
  if (!tab->answering)
    return;
  tab->answering = 0;
  tab_report_state(tab);
  webkit_web_view_evaluate_javascript(tab->view, "window.__prajnaActivity && window.__prajnaActivity.done()", -1,
                                      WORLD, NULL, NULL, NULL, NULL);
  if (ready) {
    int32_t id = tab->id;
    send_event(ZURF_EV_ANSWER_READY, &id, 4);
  }
}

static gboolean answer_quiet(gpointer data);

static void on_generating_js(GObject *o, GAsyncResult *res, gpointer data) {
  JSCValue *v = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(o), res, NULL);
  tab_t *tab = tab_find((int)(intptr_t)data);
  if (tab && tab->answering && !tab->quiet_source) {
    const gint64 age = g_get_monotonic_time() - tab->answer_since_us;
    const int generating = v && jsc_value_is_boolean(v) && jsc_value_to_boolean(v);
    if (age > MAX_ANSWER_US)
      answer_end(tab, 0);
    else if (generating || (!tab->got_text && age < NO_ANSWER_US))
      tab->quiet_source = g_timeout_add_seconds(QUIET_S, answer_quiet, tab);
    else
      answer_end(tab, tab->got_text);
  }
  if (v)
    g_object_unref(v);
}

static gboolean answer_quiet(gpointer data) {
  tab_t *tab = data;
  tab->quiet_source = 0;
  webkit_web_view_evaluate_javascript(tab->view, "!!window.__prajnaActivity && window.__prajnaActivity.generating()", -1,
                                      WORLD, NULL, NULL, on_generating_js, (gpointer)(intptr_t)tab->id);
  return G_SOURCE_REMOVE;
}

static void on_activity_message(WebKitUserContentManager *m, JSCValue *value, gpointer d) {
  (void)m;
  tab_t *tab = d;
  char *s = jsc_value_to_string(value);
  if (!s)
    return;
  if (strcmp(s, "draft") == 0) {
    tab->draft = 1;
  } else if (strcmp(s, "nodraft") == 0) {
    tab->draft = 0;
  } else if (strcmp(s, "sent") == 0) {
    tab->answering = 1;
    tab->got_text = 0;
    tab->answer_since_us = g_get_monotonic_time();
  } else if (strcmp(s, "activity") == 0) {
    tab->got_text = 1;
  }
  if (tab->answering && (s[0] == 's' || s[0] == 'a')) {
    if (tab->quiet_source)
      g_source_remove(tab->quiet_source);
    tab->quiet_source = g_timeout_add_seconds(QUIET_S, answer_quiet, tab);
  }
  g_free(s);
  tab_report_state(tab);
}

static void on_notify_media(GObject *o, GParamSpec *p, gpointer d) {
  (void)o;
  (void)p;
  tab_report_state(d);
}

/* a new document: what the old one was doing is over */
static void on_load_changed(WebKitWebView *v, WebKitLoadEvent ev, gpointer d) {
  (void)v;
  tab_t *tab = d;
  if (ev != WEBKIT_LOAD_COMMITTED)
    return;
  tab->draft = 0;
  answer_end(tab, 0);
  tab_report_state(tab);
}

static void on_notify_title(GObject *o, GParamSpec *p, gpointer d) {
  (void)p;
  tab_t *tab = d;
  send_tab_str(ZURF_EV_TITLE, tab->id, webkit_web_view_get_title(WEBKIT_WEB_VIEW(o)));
}

static void on_notify_uri(GObject *o, GParamSpec *p, gpointer d) {
  (void)p;
  tab_t *tab = d;
  send_tab_str(ZURF_EV_URL, tab->id, webkit_web_view_get_uri(WEBKIT_WEB_VIEW(o)));
  send_load_state(tab);
}

static void on_notify_load(GObject *o, GParamSpec *p, gpointer d) {
  (void)o;
  (void)p;
  send_load_state(d);
}

static void on_mouse_target_changed(WebKitWebView *v, WebKitHitTestResult *hit, guint mods,
                                    gpointer d) {
  (void)v;
  (void)mods;
  tab_t *tab = d;
  if (tab != g_active)
    return;
  const char *uri = webkit_hit_test_result_context_is_link(hit)
                        ? webkit_hit_test_result_get_link_uri(hit)
                        : "";
  send_str(ZURF_EV_LINK_HOVER, uri);
}

static gboolean on_file_chooser(WebKitWebView *v, WebKitFileChooserRequest *req, gpointer d) {
  (void)v;
  (void)d;
  int id = pending_add(G_OBJECT(req));
  if (id < 0) {
    webkit_file_chooser_request_cancel(req);
    return TRUE;
  }
  GString *accept = g_string_new(NULL);
  const gchar *const *mimes = webkit_file_chooser_request_get_mime_types(req);
  for (int i = 0; mimes && mimes[i]; i++) {
    if (accept->len)
      g_string_append_c(accept, ',');
    g_string_append(accept, mimes[i]);
  }
  int32_t ints[2] = {id, webkit_file_chooser_request_get_select_multiple(req)};
  send_ints_bytes(ZURF_EV_FILE_CHOOSER, ints, 2, accept->str, accept->len);
  g_string_free(accept, TRUE);
  return TRUE;
}

static gboolean on_permission(WebKitWebView *v, WebKitPermissionRequest *req, gpointer d) {
  (void)d;
  int kind = ZURF_PERM_OTHER;
  if (WEBKIT_IS_DEVICE_INFO_PERMISSION_REQUEST(req)) {
    /* enumerateDevices(): harmless, needed before any getUserMedia UI. */
    webkit_permission_request_allow(req);
    return TRUE;
  } else if (WEBKIT_IS_NOTIFICATION_PERMISSION_REQUEST(req)) {
    kind = ZURF_PERM_NOTIFICATIONS;
  } else if (WEBKIT_IS_GEOLOCATION_PERMISSION_REQUEST(req)) {
    kind = ZURF_PERM_GEOLOCATION;
  } else if (WEBKIT_IS_USER_MEDIA_PERMISSION_REQUEST(req)) {
    WebKitUserMediaPermissionRequest *um = WEBKIT_USER_MEDIA_PERMISSION_REQUEST(req);
    int audio = webkit_user_media_permission_is_for_audio_device(um);
    int video = webkit_user_media_permission_is_for_video_device(um);
    if (webkit_user_media_permission_is_for_display_device(um))
      kind = ZURF_PERM_SCREEN;
    else if (audio && video)
      kind = ZURF_PERM_MIC_AND_CAMERA;
    else if (video)
      kind = ZURF_PERM_CAMERA;
    else
      kind = ZURF_PERM_MICROPHONE;
  } else if (WEBKIT_IS_WEBSITE_DATA_ACCESS_PERMISSION_REQUEST(req)) {
    /* Storage access for embedded logins (e.g. Google sign-in iframes). */
    webkit_permission_request_allow(req);
    return TRUE;
  }
  int id = pending_add(G_OBJECT(req));
  if (id < 0) {
    webkit_permission_request_deny(req);
    return TRUE;
  }
  int32_t ints[2] = {id, kind};
  const char *uri = webkit_web_view_get_uri(v);
  send_ints_bytes(ZURF_EV_PERMISSION, ints, 2, uri, uri ? strlen(uri) : 0);
  return TRUE;
}

static gboolean on_show_notification(WebKitWebView *v, WebKitNotification *n, gpointer d) {
  (void)v;
  (void)d;
  const char *title = webkit_notification_get_title(n);
  const char *body = webkit_notification_get_body(n);
  GByteArray *b = g_byte_array_new();
  if (title)
    g_byte_array_append(b, (const guint8 *)title, strlen(title));
  g_byte_array_append(b, (const guint8 *)"", 1);
  if (body)
    g_byte_array_append(b, (const guint8 *)body, strlen(body));
  send_event(ZURF_EV_NOTIFICATION, b->data, b->len);
  g_byte_array_unref(b);
  return TRUE;
}

static gboolean on_context_menu(WebKitWebView *v, WebKitContextMenu *menu,
                                WebKitHitTestResult *hit, gpointer d) {
  (void)v;
  (void)menu;
  tab_t *tab = d;
  if (tab != g_active)
    return TRUE;
  int32_t flags = 0;
  const char *link = "", *media = "";
  if (webkit_hit_test_result_context_is_editable(hit))
    flags |= ZURF_CTX_EDITABLE;
  if (webkit_hit_test_result_context_is_selection(hit))
    flags |= ZURF_CTX_SELECTION;
  if (webkit_hit_test_result_context_is_link(hit)) {
    flags |= ZURF_CTX_LINK;
    link = webkit_hit_test_result_get_link_uri(hit);
  }
  if (webkit_hit_test_result_context_is_image(hit)) {
    flags |= ZURF_CTX_IMAGE;
    media = webkit_hit_test_result_get_image_uri(hit);
  } else if (webkit_hit_test_result_context_is_media(hit)) {
    flags |= ZURF_CTX_MEDIA;
    media = webkit_hit_test_result_get_media_uri(hit);
  }
  GByteArray *b = g_byte_array_new();
  int32_t ints[3] = {(int32_t)g_ptr_x, (int32_t)g_ptr_y, flags};
  g_byte_array_append(b, (const guint8 *)ints, sizeof(ints));
  if (link)
    g_byte_array_append(b, (const guint8 *)link, strlen(link));
  g_byte_array_append(b, (const guint8 *)"", 1);
  if (media)
    g_byte_array_append(b, (const guint8 *)media, strlen(media));
  g_byte_array_append(b, (const guint8 *)"", 1);
  send_event(ZURF_EV_CONTEXT_MENU, b->data, b->len);
  g_byte_array_unref(b);
  return TRUE; /* no native menu in WPE: the host draws its own */
}

static int is_web_scheme(const char *uri) {
  return uri && (g_str_has_prefix(uri, "http:") || g_str_has_prefix(uri, "https:") ||
                 g_str_has_prefix(uri, "about:") || g_str_has_prefix(uri, "data:") ||
                 g_str_has_prefix(uri, "blob:") || g_str_has_prefix(uri, "file:") ||
                 g_str_has_prefix(uri, "javascript:"));
}

/* window.open / target=_blank / middle-click. Script-opened windows (OAuth
 * popups need window.opener) become a related tab, closed again by the
 * page's window.close(); links go to a new tab or the system browser,
 * depending on new-window-policy. */
static WebKitWebView *on_create(WebKitWebView *v, WebKitNavigationAction *nav, gpointer d) {
  tab_t *opener = d;
  WebKitURIRequest *rq = webkit_navigation_action_get_request(nav);
  const char *uri = rq ? webkit_uri_request_get_uri(rq) : NULL;
  WebKitNavigationType type = webkit_navigation_action_get_navigation_type(nav);

  const int is_link = type == WEBKIT_NAVIGATION_TYPE_LINK_CLICKED;
  if (!(is_link ? g_links_as_tabs : g_popups_as_tabs)) {
    if (uri && uri[0] && strcmp(uri, "about:blank") != 0)
      send_str(ZURF_EV_OPEN_EXTERNAL, uri);
    return NULL;
  }
  /* the related view brings its display, context and session */
  WebKitWebView *nv = g_object_new(WEBKIT_TYPE_WEB_VIEW, "related-view", v, NULL);
  tab_t *tab = tab_register(nv, opener ? opener->id : 0, is_link ? 0 : ZURF_TAB_POPUP);
  if (!tab) {
    g_object_unref(nv);
    return NULL;
  }
  return nv; /* WebKit loads the request into it */
}

static void tab_close(int id);

static void on_close(WebKitWebView *v, gpointer d) {
  (void)v;
  tab_t *tab = d;
  tab_close(tab->id);
}

static gboolean on_decide_policy(WebKitWebView *v, WebKitPolicyDecision *dec,
                                 WebKitPolicyDecisionType type, gpointer d) {
  (void)v;
  (void)d;
  if (type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION) {
    WebKitNavigationAction *nav =
        webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(dec));
    WebKitURIRequest *rq = webkit_navigation_action_get_request(nav);
    const char *uri = rq ? webkit_uri_request_get_uri(rq) : NULL;
    if (uri && !is_web_scheme(uri)) {
      /* mailto:, tel:, apps' custom schemes → let the desktop handle them */
      send_str(ZURF_EV_OPEN_EXTERNAL, uri);
      webkit_policy_decision_ignore(dec);
      return TRUE;
    }
  } else if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE) {
    WebKitResponsePolicyDecision *r = WEBKIT_RESPONSE_POLICY_DECISION(dec);
    if (!webkit_response_policy_decision_is_mime_type_supported(r) &&
        webkit_response_policy_decision_is_main_frame_main_resource(r)) {
      webkit_policy_decision_download(dec);
      return TRUE;
    }
  }
  return FALSE;
}

static gboolean on_script_dialog(WebKitWebView *v, WebKitScriptDialog *dlg, gpointer d) {
  tab_t *tab = d;
  const WebKitScriptDialogType type = webkit_script_dialog_get_dialog_type(dlg);
  switch (type) {
  case WEBKIT_SCRIPT_DIALOG_BEFORE_UNLOAD_CONFIRM: /* the user asked to leave */
    webkit_script_dialog_confirm_set_confirmed(dlg, TRUE);
    break;
  case WEBKIT_SCRIPT_DIALOG_CONFIRM:
  case WEBKIT_SCRIPT_DIALOG_PROMPT: {
    /* The user's to answer: held until ZURF_OP_SCRIPT_DIALOG_REPLY. With no
     * room to ask, the answer is "cancel" (WebKit's default), never "OK". */
    for (int i = 0; i < MAX_PENDING; i++) {
      if (g_dialogs[i].dlg)
        continue;
      g_dialogs[i] = (dialog_t){g_next_req_id++, tab, webkit_script_dialog_ref(dlg)};
      const int prompt = type == WEBKIT_SCRIPT_DIALOG_PROMPT;
      int32_t ints[2] = {g_dialogs[i].id, prompt ? ZURF_DIALOG_PROMPT : ZURF_DIALOG_CONFIRM};
      const char *parts[3] = {webkit_script_dialog_get_message(dlg),
                              prompt ? webkit_script_dialog_prompt_get_default_text(dlg) : NULL,
                              webkit_web_view_get_uri(v)};
      GByteArray *b = g_byte_array_new();
      for (int k = 0; k < 3; k++) {
        if (parts[k])
          g_byte_array_append(b, (const guint8 *)parts[k], strlen(parts[k]));
        g_byte_array_append(b, (const guint8 *)"", 1);
      }
      send_ints_bytes(ZURF_EV_SCRIPT_DIALOG, ints, 2, b->data, b->len);
      g_byte_array_unref(b);
      break;
    }
    break;
  }
  default: { /* alert(): surface it as a notification rather than drop it */
    const char *msg = webkit_script_dialog_get_message(dlg);
    GByteArray *b = g_byte_array_new();
    const char *title = webkit_web_view_get_title(v);
    if (title)
      g_byte_array_append(b, (const guint8 *)title, strlen(title));
    g_byte_array_append(b, (const guint8 *)"", 1);
    if (msg)
      g_byte_array_append(b, (const guint8 *)msg, strlen(msg));
    send_event(ZURF_EV_NOTIFICATION, b->data, b->len);
    g_byte_array_unref(b);
    break;
  }
  }
  return TRUE;
}

static void on_web_process_terminated(WebKitWebView *v, WebKitWebProcessTerminationReason r,
                                      gpointer d) {
  g_warning("web process terminated (reason %d), reloading", (int)r);
  send_event(ZURF_EV_CRASHED, NULL, 0);
  tab_t *tab = d;
  dialogs_drop_tab(tab);
  tab->draft = 0;
  answer_end(tab, 0);
  tab_report_state(tab);
  webkit_web_view_reload(v);
}

static void on_found_text(WebKitFindController *fc, guint count, gpointer d) {
  (void)fc;
  (void)d;
  int32_t c = (int32_t)count;
  send_event(ZURF_EV_FIND_RESULT, &c, 4);
}

static void on_failed_to_find(WebKitFindController *fc, gpointer d) {
  (void)fc;
  (void)d;
  int32_t c = 0;
  send_event(ZURF_EV_FIND_RESULT, &c, 4);
}

static tab_t *tab_register(WebKitWebView *view, int opener_id, int flags) {
  int slot = -1;
  for (int i = 0; i < MAX_TABS; i++) {
    if (!g_tabs[i]) {
      slot = i;
      break;
    }
  }
  if (slot < 0)
    return NULL;
  tab_t *tab = g_new0(tab_t, 1);
  tab->id = g_next_tab_id++;
  tab->opener_id = opener_id;
  tab->flags = flags;
  tab->view = view;
  tab->wview = webkit_web_view_get_wpe_view(view);
  /* The view owns `tab`: freed when the view finalizes, so late callbacks
   * holding `tab` as user data never touch freed memory. */
  g_object_set_data_full(G_OBJECT(view), "prajna-tab-owner", tab, tab_free);
  g_object_set_data(G_OBJECT(tab->wview), "prajna-tab", tab);

  g_signal_connect(view, "notify::title", G_CALLBACK(on_notify_title), tab);
  g_signal_connect(view, "notify::uri", G_CALLBACK(on_notify_uri), tab);
  g_signal_connect(view, "notify::estimated-load-progress", G_CALLBACK(on_notify_load), tab);
  g_signal_connect(view, "notify::is-loading", G_CALLBACK(on_notify_load), tab);
  g_signal_connect(view, "mouse-target-changed", G_CALLBACK(on_mouse_target_changed), tab);
  g_signal_connect(view, "run-file-chooser", G_CALLBACK(on_file_chooser), tab);
  g_signal_connect(view, "permission-request", G_CALLBACK(on_permission), tab);
  g_signal_connect(view, "show-notification", G_CALLBACK(on_show_notification), tab);
  g_signal_connect(view, "context-menu", G_CALLBACK(on_context_menu), tab);
  g_signal_connect(view, "create", G_CALLBACK(on_create), tab);
  g_signal_connect(view, "close", G_CALLBACK(on_close), tab);
  g_signal_connect(view, "decide-policy", G_CALLBACK(on_decide_policy), tab);
  g_signal_connect(view, "script-dialog", G_CALLBACK(on_script_dialog), tab);
  g_signal_connect(view, "web-process-terminated", G_CALLBACK(on_web_process_terminated), tab);
  WebKitFindController *fc = webkit_web_view_get_find_controller(view);
  g_signal_connect(fc, "found-text", G_CALLBACK(on_found_text), tab);
  g_signal_connect(fc, "failed-to-find-text", G_CALLBACK(on_failed_to_find), tab);

  g_signal_connect(view, "load-changed", G_CALLBACK(on_load_changed), tab);
  g_signal_connect(view, "notify::is-playing-audio", G_CALLBACK(on_notify_media), tab);
  g_signal_connect(view, "notify::microphone-capture-state", G_CALLBACK(on_notify_media), tab);
  g_signal_connect(view, "notify::camera-capture-state", G_CALLBACK(on_notify_media), tab);
  g_signal_connect(view, "notify::display-capture-state", G_CALLBACK(on_notify_media), tab);
  WebKitUserContentManager *ucm = webkit_web_view_get_user_content_manager(view);
  webkit_user_content_manager_register_script_message_handler(ucm, "prajna", WORLD);
  g_signal_connect(ucm, "script-message-received::prajna", G_CALLBACK(on_activity_message), tab);
  webkit_web_view_set_zoom_level(view, g_zoom);

  g_tabs[slot] = tab;
  tab_apply_transparency(tab);
  view_apply_geometry(tab);
  wpe_view_map(tab->wview);
  wpe_view_set_visible(tab->wview, FALSE);
  if (flags & ZURF_TAB_BACKGROUND) {
    int32_t v[3] = {tab->id, tab->opener_id, flags};
    send_event(ZURF_EV_TAB, v, sizeof(v)); /* created, not shown */
  } else {
    tab_activate(tab); /* new tabs (incl. popups) are born active */
  }
  return tab;
}

static void tab_free(gpointer p) {
  tab_t *tab = p;
  g_free(tab->pending_url);
  g_free(tab);
}

/* A new tab with `url`. In the background it only remembers the address
 * and loads it when first shown: restoring a session then costs one page
 * load, not one per tab competing for the same web process. */
static tab_t *tab_new(const char *url, int background) {
  WebKitWebView *view = g_object_new(WEBKIT_TYPE_WEB_VIEW,
                                     "display", g_display,
                                     "web-context", g_context,
                                     "network-session", g_session,
                                     "settings", g_settings,
                                     NULL);
  tab_t *tab = tab_register(view, 0, background ? ZURF_TAB_BACKGROUND : 0);
  if (!tab) {
    g_object_unref(view);
    return NULL;
  }
  const char *u = url && url[0] ? url : "about:blank";
  if (background) {
    tab->pending_url = g_strdup(u);
    send_tab_str(ZURF_EV_URL, tab->id, u);
  } else {
    webkit_web_view_load_uri(view, u);
  }
  return tab;
}

static void tab_close(int id) {
  for (int i = 0; i < MAX_TABS; i++) {
    tab_t *tab = g_tabs[i];
    if (!tab || tab->id != id)
      continue;
    g_tabs[i] = NULL;
    int opener = tab->opener_id;
    if (g_active == tab) {
      g_active = NULL;
      tab_t *next = tab_find(opener);
      for (int j = 0; !next && j < MAX_TABS; j++)
        next = g_tabs[j];
      tab_activate(next);
    }
    dialogs_drop_tab(tab);
    if (tab->quiet_source)
      g_source_remove(tab->quiet_source);
    tab->quiet_source = 0;
    WebKitWebView *view = tab->view;
    g_signal_handlers_disconnect_by_data(webkit_web_view_get_user_content_manager(view), tab);
    g_object_set_data(G_OBJECT(tab->wview), "prajna-tab", NULL);
    g_signal_handlers_disconnect_by_data(view, tab);
    g_signal_handlers_disconnect_by_data(webkit_web_view_get_find_controller(view), tab);
    int32_t v = id;
    send_event(ZURF_EV_TAB_CLOSED, &v, 4);
    g_object_unref(view); /* finalizes the view, then frees `tab` */
    return;
  }
}

/* ------------------------------------------------------------------------ */
/* downloads                                                                */

static download_t *dl_find(WebKitDownload *dl) {
  for (guint i = 0; i < g_downloads->len; i++) {
    download_t *d = g_ptr_array_index(g_downloads, i);
    if (d->dl == dl)
      return d;
  }
  return NULL;
}

static void dl_report(download_t *d, int state) {
  struct {
    int32_t id, state;
    int64_t received, total;
  } __attribute__((packed)) hdr;
  hdr.id = d->id;
  hdr.state = state;
  hdr.received = (int64_t)webkit_download_get_received_data_length(d->dl);
  WebKitURIResponse *resp = webkit_download_get_response(d->dl);
  hdr.total = resp ? (int64_t)webkit_uri_response_get_content_length(resp) : 0;
  size_t plen = d->path ? strlen(d->path) : 0;
  uint8_t *buf = g_malloc(sizeof(hdr) + plen);
  memcpy(buf, &hdr, sizeof(hdr));
  if (plen)
    memcpy(buf + sizeof(hdr), d->path, plen);
  send_event(ZURF_EV_DOWNLOAD, buf, (uint32_t)(sizeof(hdr) + plen));
  g_free(buf);
}

static char *unique_path(const char *dir, const char *name) {
  char *base = g_path_get_basename(name && name[0] ? name : "download");
  /* never let a server pick the directory */
  for (char *p = base; *p; p++)
    if (*p == '/')
      *p = '_';
  char *path = g_build_filename(dir, base, NULL);
  if (!g_file_test(path, G_FILE_TEST_EXISTS)) {
    g_free(base);
    return path;
  }
  g_free(path);
  const char *dot = strrchr(base, '.');
  size_t stem = dot && dot != base ? (size_t)(dot - base) : strlen(base);
  for (int n = 1; n < 10000; n++) {
    char *cand = g_strdup_printf("%.*s (%d)%s", (int)stem, base, n, base + stem);
    path = g_build_filename(dir, cand, NULL);
    g_free(cand);
    if (!g_file_test(path, G_FILE_TEST_EXISTS))
      break;
    g_free(path);
    path = NULL;
  }
  g_free(base);
  return path;
}

static gboolean on_dl_decide_destination(WebKitDownload *dl, const char *suggested, gpointer u) {
  (void)u;
  download_t *d = dl_find(dl);
  const char *dir = g_download_dir ? g_download_dir : g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
  if (!dir)
    dir = g_get_home_dir();
  g_mkdir_with_parents(dir, 0755);
  char *path = unique_path(dir, suggested);
  if (!path) {
    webkit_download_cancel(dl);
    return TRUE;
  }
  webkit_download_set_destination(dl, path);
  if (d) {
    g_free(d->path);
    d->path = path;
    dl_report(d, ZURF_DL_STARTED);
  } else {
    g_free(path);
  }
  return TRUE;
}

static void on_dl_received(WebKitDownload *dl, guint64 len, gpointer u) {
  (void)len;
  (void)u;
  download_t *d = dl_find(dl);
  if (!d)
    return;
  gint64 now = g_get_monotonic_time();
  if (now - d->last_report_us < 250000)
    return;
  d->last_report_us = now;
  dl_report(d, ZURF_DL_PROGRESS);
}

static void on_dl_failed(WebKitDownload *dl, GError *err, gpointer u) {
  (void)u;
  download_t *d = dl_find(dl);
  if (!d)
    return;
  d->failed = 1;
  int cancelled = g_error_matches(err, WEBKIT_DOWNLOAD_ERROR, WEBKIT_DOWNLOAD_ERROR_CANCELLED_BY_USER);
  dl_report(d, cancelled ? ZURF_DL_CANCELLED : ZURF_DL_FAILED);
}

static void on_dl_finished(WebKitDownload *dl, gpointer u) {
  (void)u;
  download_t *d = dl_find(dl);
  if (!d)
    return;
  if (!d->failed)
    dl_report(d, ZURF_DL_FINISHED);
  g_ptr_array_remove(g_downloads, d);
}

static void dl_free(gpointer p) {
  download_t *d = p;
  g_signal_handlers_disconnect_by_data(d->dl, NULL);
  g_object_unref(d->dl);
  g_free(d->path);
  g_free(d);
}

static void on_download_started(WebKitNetworkSession *s, WebKitDownload *dl, gpointer u) {
  (void)s;
  (void)u;
  download_t *d = g_new0(download_t, 1);
  d->id = g_next_dl_id++;
  d->dl = g_object_ref(dl);
  g_ptr_array_add(g_downloads, d);
  g_signal_connect(dl, "decide-destination", G_CALLBACK(on_dl_decide_destination), NULL);
  g_signal_connect(dl, "received-data", G_CALLBACK(on_dl_received), NULL);
  g_signal_connect(dl, "failed", G_CALLBACK(on_dl_failed), NULL);
  g_signal_connect(dl, "finished", G_CALLBACK(on_dl_finished), NULL);
}

static void dl_cancel(int id) {
  for (guint i = 0; i < g_downloads->len; i++) {
    download_t *d = g_ptr_array_index(g_downloads, i);
    if (d->id == id) {
      webkit_download_cancel(d->dl);
      return;
    }
  }
}

/* ------------------------------------------------------------------------ */
/* input                                                                    */

static guint32 now_ms(void) { return (guint32)(g_get_monotonic_time() / 1000); }

static WPEModifiers map_mods(int m) {
  WPEModifiers w = 0;
  if (m & ZURF_MOD_SHIFT)
    w |= WPE_MODIFIER_KEYBOARD_SHIFT;
  if (m & ZURF_MOD_CTRL)
    w |= WPE_MODIFIER_KEYBOARD_CONTROL;
  if (m & ZURF_MOD_ALT)
    w |= WPE_MODIFIER_KEYBOARD_ALT;
  if (m & ZURF_MOD_META)
    w |= WPE_MODIFIER_KEYBOARD_META;
  if (m & ZURF_MOD_BUTTON_LEFT)
    w |= WPE_MODIFIER_POINTER_BUTTON1;
  if (m & ZURF_MOD_BUTTON_MIDDLE)
    w |= WPE_MODIFIER_POINTER_BUTTON2;
  if (m & ZURF_MOD_BUTTON_RIGHT)
    w |= WPE_MODIFIER_POINTER_BUTTON3;
  return w;
}

static void dispatch(WPEEvent *ev) {
  if (g_active)
    wpe_view_event(g_active->wview, ev);
  wpe_event_unref(ev);
}

static void key_event(guint keyval, guint keycode, int down, WPEModifiers mods) {
  if (!g_active || (!keyval && !keycode))
    return;
  if (keycode == 0) {
    /* No hardware code from the host: derive one so `KeyboardEvent.code`
     * is meaningful (the keymap is a default XKB one). */
    WPEKeymapEntry *e = NULL;
    guint n = 0;
    if (wpe_keymap_get_entries_for_keyval(wpe_display_get_keymap(g_display), keyval, &e, &n) && n)
      keycode = e[0].keycode;
    g_free(e);
  }
  dispatch(wpe_event_keyboard_new(down ? WPE_EVENT_KEYBOARD_KEY_DOWN : WPE_EVENT_KEYBOARD_KEY_UP,
                                  g_active->wview, WPE_INPUT_SOURCE_KEYBOARD, now_ms(), mods,
                                  keycode, keyval));
}

/* Zurf's Windows-VK keys (kept for protocol compatibility). */
static guint keyval_of_vk(int vk) {
  switch (vk) {
  case 0x08: return WPE_KEY_BackSpace;
  case 0x09: return WPE_KEY_Tab;
  case 0x0d: return WPE_KEY_Return;
  case 0x1b: return WPE_KEY_Escape;
  case 0x20: return WPE_KEY_space;
  case 0x21: return WPE_KEY_Page_Up;
  case 0x22: return WPE_KEY_Page_Down;
  case 0x23: return WPE_KEY_End;
  case 0x24: return WPE_KEY_Home;
  case 0x25: return WPE_KEY_Left;
  case 0x26: return WPE_KEY_Up;
  case 0x27: return WPE_KEY_Right;
  case 0x28: return WPE_KEY_Down;
  case 0x2d: return WPE_KEY_Insert;
  case 0x2e: return WPE_KEY_Delete;
  case 0x74: return WPE_KEY_F5;
  default:
    if (vk >= 'A' && vk <= 'Z')
      return (guint)(vk - 'A' + 'a');
    if (vk >= '0' && vk <= '9')
      return (guint)vk;
    return 0;
  }
}

static void op_key_vk(int vk, int down, int mods) {
  int printable = (vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9') || vk == 0x20;
  if (printable && (mods & (ZURF_MOD_CTRL | ZURF_MOD_ALT)) == 0)
    return; /* text arrives via ZURF_OP_TEXT */
  key_event(keyval_of_vk(vk), 0, down, map_mods(mods));
}

static void op_text(const char *utf8) {
  for (const char *p = utf8; p && *p; p = g_utf8_next_char(p)) {
    gunichar c = g_utf8_get_char_validated(p, -1);
    if (c == (gunichar)-1 || c == (gunichar)-2)
      break;
    guint kv = wpe_unicode_to_keyval(c);
    key_event(kv, 0, 1, 0);
    key_event(kv, 0, 0, 0);
  }
}

static void pointer_enter_if_needed(double x, double y, WPEModifiers mods) {
  if (g_ptr_inside || !g_active)
    return;
  g_ptr_inside = 1;
  dispatch(wpe_event_pointer_move_new(WPE_EVENT_POINTER_ENTER, g_active->wview,
                                      WPE_INPUT_SOURCE_MOUSE, now_ms(), mods, x, y, 0, 0));
}

static void op_mouse_move(int x, int y, int mods) {
  if (!g_active)
    return;
  WPEModifiers m = map_mods(mods);
  pointer_enter_if_needed(x, y, m);
  double dx = x - g_ptr_x, dy = y - g_ptr_y;
  g_ptr_x = x;
  g_ptr_y = y;
  dispatch(wpe_event_pointer_move_new(WPE_EVENT_POINTER_MOVE, g_active->wview,
                                      WPE_INPUT_SOURCE_MOUSE, now_ms(), m, x, y, dx, dy));
}

static void op_mouse_leave(void) {
  if (!g_active || !g_ptr_inside)
    return;
  g_ptr_inside = 0;
  dispatch(wpe_event_pointer_move_new(WPE_EVENT_POINTER_LEAVE, g_active->wview,
                                      WPE_INPUT_SOURCE_MOUSE, now_ms(), 0, g_ptr_x, g_ptr_y, 0, 0));
}

static void op_mouse_button(int x, int y, int button, int down, int clicks, int mods) {
  if (!g_active)
    return;
  guint b = button == 1 ? WPE_BUTTON_MIDDLE : button == 2 ? WPE_BUTTON_SECONDARY : WPE_BUTTON_PRIMARY;
  WPEModifiers m = map_mods(mods);
  guint32 t = now_ms();
  pointer_enter_if_needed(x, y, m);
  g_ptr_x = x;
  g_ptr_y = y;
  if (down)
    g_press_count = clicks > 0 ? (guint)clicks
                               : wpe_view_compute_press_count(g_active->wview, x, y, b, t);
  dispatch(wpe_event_pointer_button_new(down ? WPE_EVENT_POINTER_DOWN : WPE_EVENT_POINTER_UP,
                                        g_active->wview, WPE_INPUT_SOURCE_MOUSE, t, m, b, x, y,
                                        down ? (g_press_count ? g_press_count : 1) : 0));
}

/* WPE deltas: +dy = scroll up; precise = pixels/2.5, otherwise wheel steps. */
static void scroll(double x, double y, double dx, double dy, int precise) {
  if (!g_active)
    return;
  pointer_enter_if_needed(x, y, 0);
  dispatch(wpe_event_scroll_new(g_active->wview,
                                precise ? WPE_INPUT_SOURCE_TOUCHPAD : WPE_INPUT_SOURCE_MOUSE,
                                now_ms(), 0, dx, dy, precise, FALSE, x, y));
}

static void op_resize(int w, int h) {
  if (w <= 0 || h <= 0)
    return;
  g_width = w;
  g_height = h;
  for (int i = 0; i < MAX_TABS; i++)
    if (g_tabs[i])
      view_apply_geometry(g_tabs[i]);
}

static void op_set_scale(int pct) {
  double s = pct / 100.0;
  if (s < 0.5 || s > 4.0)
    return;
  g_scale = s;
  WPEScreen *scr = z_display_screen();
  if (scr)
    wpe_screen_set_scale(scr, s);
  for (int i = 0; i < MAX_TABS; i++)
    if (g_tabs[i])
      view_apply_geometry(g_tabs[i]);
}

static void op_focus(int focused) {
  g_focused = focused;
  if (!g_active)
    return;
  if (focused)
    wpe_view_focus_in(g_active->wview);
  else
    wpe_view_focus_out(g_active->wview);
}

/* ------------------------------------------------------------------------ */
/* clipboard from host                                                      */

static void op_clipboard_set(const uint8_t *p, uint32_t len) {
  WPEClipboardContent *c = wpe_clipboard_content_new();
  uint32_t off = 0;
  int any = 0;
  while (off + 4 <= len) {
    uint32_t ml;
    memcpy(&ml, p + off, 4);
    off += 4;
    if (off + ml + 4 > len)
      break;
    char *mime = g_strndup((const char *)p + off, ml);
    off += ml;
    uint32_t dl;
    memcpy(&dl, p + off, 4);
    off += 4;
    if (off + dl > len) {
      g_free(mime);
      break;
    }
    if (is_text_mime(mime)) {
      char *t = g_strndup((const char *)p + off, dl);
      wpe_clipboard_content_set_text(c, t);
      g_free(t);
    } else {
      GBytes *b = g_bytes_new(p + off, dl);
      wpe_clipboard_content_set_bytes(c, mime, b);
      g_bytes_unref(b);
    }
    any = 1;
    g_free(mime);
    off += dl;
  }
  g_clip_from_host = 1;
  wpe_clipboard_set_content(wpe_display_get_clipboard(g_display), any ? c : NULL);
  g_clip_from_host = 0;
  wpe_clipboard_content_unref(c);
}

/* ------------------------------------------------------------------------ */
/* JS helpers                                                               */

/* ---- dropped files ---- */

static void drop_result(int32_t r) { send_event(ZURF_EV_DROP_RESULT, &r, 4); }

static void on_drop_js(GObject *obj, GAsyncResult *res, gpointer data) {
  (void)data;
  GError *err = NULL;
  JSCValue *v = webkit_web_view_call_async_javascript_function_finish(WEBKIT_WEB_VIEW(obj), res, &err);
  if (err) {
    g_warning("dropping files: %s", err->message);
    g_error_free(err);
  }
  drop_result(v && jsc_value_is_boolean(v) && jsc_value_to_boolean(v) ? ZURF_DROP_OK : ZURF_DROP_REFUSED);
  if (v)
    g_object_unref(v);
}

static void op_drop_files(int x, int y, const char *list) {
  if (!g_active)
    return;
  char **paths = g_strsplit(list, "\n", -1);
  GString *files = g_string_new(NULL);
  gsize total = 0;
  int problem = 0;
  for (int i = 0; paths[i] && !problem; i++) {
    if (!paths[i][0])
      continue;
    struct stat st;
    char *data = NULL;
    gsize len = 0;
    if (stat(paths[i], &st) != 0 || !S_ISREG(st.st_mode))
      problem = ZURF_DROP_UNREADABLE;
    else if ((total += (gsize)st.st_size) > ZURF_DROP_MAX_BYTES)
      problem = ZURF_DROP_TOO_BIG;
    else if (!g_file_get_contents(paths[i], &data, &len, NULL))
      problem = ZURF_DROP_UNREADABLE;
    if (problem)
      break;
    char *name = g_path_get_basename(paths[i]);
    char *name64 = g_base64_encode((const guchar *)name, strlen(name));
    char *type = g_content_type_guess(paths[i], (const guchar *)data, MIN(len, 4096), NULL);
    char *mime = g_content_type_get_mime_type(type);
    char *data64 = g_base64_encode((const guchar *)data, len);
    g_string_append_printf(files, "%s %s ", name64, mime ? mime : "application/octet-stream");
    g_string_append(files, data64);
    g_string_append_c(files, '\n');
    g_free(data64);
    g_free(mime);
    g_free(type);
    g_free(name64);
    g_free(name);
    g_free(data);
  }
  g_strfreev(paths);
  if (problem || !files->len) {
    drop_result(problem ? problem : ZURF_DROP_UNREADABLE);
  } else {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    /* CSS pixels: the page zoom sits between them and ours */
    g_variant_builder_add(&b, "{sv}", "x", g_variant_new_double(x / g_zoom));
    g_variant_builder_add(&b, "{sv}", "y", g_variant_new_double(y / g_zoom));
    g_variant_builder_add(&b, "{sv}", "files", g_variant_new_string(files->str));
    webkit_web_view_call_async_javascript_function(g_active->view, DROP_FILES_JS, -1, g_variant_builder_end(&b),
                                                   WORLD, NULL, NULL, on_drop_js, NULL);
  }
  g_string_free(files, TRUE);
}

/* Only the page can read its blob: URLs: it saves them itself. */
static void op_save_media(const char *url) {
  if (!g_active)
    return;
  if (!g_str_has_prefix(url, "blob:") && !g_str_has_prefix(url, "data:")) {
    WebKitDownload *dl = webkit_web_view_download_uri(g_active->view, url);
    if (dl)
      g_object_unref(dl);
    return;
  }
  GVariantBuilder b;
  g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&b, "{sv}", "url", g_variant_new_string(url));
  webkit_web_view_call_async_javascript_function(g_active->view,
      "const a = document.createElement('a'); a.href = url; a.download = 'image'; a.click();", -1,
      g_variant_builder_end(&b), WORLD, NULL, NULL, NULL, NULL);
}

static void on_selection_js(GObject *obj, GAsyncResult *res, gpointer data) {
  (void)data;
  JSCValue *v = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(obj), res, NULL);
  if (!v)
    return;
  if (jsc_value_is_string(v)) {
    char *s = jsc_value_to_string(v);
    if (s && s[0])
      send_str(ZURF_EV_CLIPBOARD, s);
    g_free(s);
  }
  g_object_unref(v);
}

static void on_eval_ret_js(GObject *obj, GAsyncResult *res, gpointer data) {
  int32_t req = (int32_t)(intptr_t)data;
  JSCValue *v = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(obj), res, NULL);
  char *s = NULL;
  if (v && !jsc_value_is_undefined(v) && !jsc_value_is_null(v))
    s = jsc_value_is_string(v) ? jsc_value_to_string(v) : jsc_value_to_json(v, 0);
  send_ints_bytes(ZURF_EV_JS_RESULT, &req, 1, s, s ? strlen(s) : 0);
  g_free(s);
  if (v)
    g_object_unref(v);
}

/* ------------------------------------------------------------------------ */
/* find                                                                     */

static void op_find(int flags, const char *text) {
  if (!g_active)
    return;
  WebKitFindController *fc = webkit_web_view_get_find_controller(g_active->view);
  if (!text || !text[0]) {
    webkit_find_controller_search_finish(fc);
    g_clear_pointer(&g_find_text, g_free);
    return;
  }
  guint32 opts = WEBKIT_FIND_OPTIONS_WRAP_AROUND;
  if (!(flags & ZURF_FIND_CASE_SENSITIVE))
    opts |= WEBKIT_FIND_OPTIONS_CASE_INSENSITIVE;
  if (g_find_text && strcmp(g_find_text, text) == 0) {
    if (flags & ZURF_FIND_BACKWARDS)
      webkit_find_controller_search_previous(fc);
    else
      webkit_find_controller_search_next(fc);
    return;
  }
  g_free(g_find_text);
  g_find_text = g_strdup(text);
  if (flags & ZURF_FIND_BACKWARDS)
    opts |= WEBKIT_FIND_OPTIONS_BACKWARDS;
  webkit_find_controller_search(fc, text, opts, 1000);
}

/* ------------------------------------------------------------------------ */
/* prefs                                                                    */

/* Toggle a WebKit runtime feature by identifier (see
 * webkit_settings_get_all_features); unknown ids are ignored so the engine
 * keeps working across WebKit versions. */
static void set_feature(const char *id, gboolean on) {
  WebKitFeatureList *all = webkit_settings_get_all_features();
  for (gsize i = 0; i < webkit_feature_list_get_length(all); i++) {
    WebKitFeature *f = webkit_feature_list_get(all, i);
    if (strcmp(webkit_feature_get_identifier(f), id) == 0) {
      webkit_settings_set_feature_enabled(g_settings, f, on);
      break;
    }
  }
  webkit_feature_list_unref(all);
}

static int truthy(const char *v) { return v && (v[0] == '1' || v[0] == 't' || v[0] == 'y'); }

/* Transparent page background: the WebKit base colour is cleared and the
 * page's own background containers are made see-through by a user script
 * (clear_background.js), so the blurred Plasma popup shows behind the chat.
 * Installs all of the tab's user scripts, activity.js included. */
static void tab_apply_transparency(tab_t *tab) {
  WebKitWebView *view = tab->view;
  WebKitUserContentManager *ucm = webkit_web_view_get_user_content_manager(view);
  webkit_user_content_manager_remove_all_scripts(ucm);
  webkit_user_content_manager_remove_all_style_sheets(ucm);
  WebKitUserScript *act = webkit_user_script_new_for_world(
      ACTIVITY_JS, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME, WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START,
      WORLD, NULL, NULL);
  webkit_user_content_manager_add_script(ucm, act);
  webkit_user_script_unref(act);
  WebKitColor bg = {1, 1, 1, g_transparent ? 0 : 1};
  webkit_web_view_set_background_color(view, &bg);
  if (g_transparent) {
    WebKitUserStyleSheet *css = webkit_user_style_sheet_new(
        "html:not([data-prajna-probe]),html:not([data-prajna-probe])>body,"
        "[data-prajna-clear],[data-prajna-clear-before]::before,[data-prajna-clear-after]::after,"
        "[data-prajna-clear-i]:not(:hover):not(:active):not(:focus-visible)"
        "{background-color:transparent!important}"
        "[data-prajna-clear-img]{background-image:none!important}",
        WEBKIT_USER_CONTENT_INJECT_TOP_FRAME, WEBKIT_USER_STYLE_LEVEL_USER, NULL, NULL);
    webkit_user_content_manager_add_style_sheet(ucm, css);
    webkit_user_style_sheet_unref(css);
    WebKitUserScript *js = webkit_user_script_new(
        CLEAR_BACKGROUND_JS, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
    webkit_user_content_manager_add_script(ucm, js);
    webkit_user_script_unref(js);
  }
  /* the page already shown: start/stop in place, no reload */
  webkit_web_view_evaluate_javascript(view,
      g_transparent ? CLEAR_BACKGROUND_JS : "window.__prajnaClear && window.__prajnaClear.stop()",
      -1, NULL, NULL, NULL, NULL, NULL);
}

static void apply_pref(const char *k, const char *v) {
  if (strcmp(k, "user-agent") == 0) {
    if (v[0])
      webkit_settings_set_user_agent(g_settings, v);
    else
      webkit_settings_set_user_agent_with_application_details(g_settings, NULL, NULL);
  } else if (strcmp(k, "download-dir") == 0) {
    g_free(g_download_dir);
    g_download_dir = v[0] ? g_strdup(v) : NULL;
  } else if (strcmp(k, "dark-mode") == 0) {
    wpe_settings_set_boolean(wpe_display_get_settings(g_display), WPE_SETTING_DARK_MODE,
                             truthy(v), WPE_SETTINGS_SOURCE_APPLICATION, NULL);
  } else if (strcmp(k, "js-open-windows") == 0) {
    webkit_settings_set_javascript_can_open_windows_automatically(g_settings, truthy(v));
  } else if (strcmp(k, "js-clipboard") == 0) {
    webkit_settings_set_javascript_can_access_clipboard(g_settings, truthy(v));
  } else if (strcmp(k, "media-gesture") == 0) {
    webkit_settings_set_media_playback_requires_user_gesture(g_settings, truthy(v));
  } else if (strcmp(k, "spatial-nav") == 0) {
    webkit_settings_set_enable_spatial_navigation(g_settings, truthy(v));
  } else if (strcmp(k, "max-fps") == 0) {
    int fps = atoi(v);
    if (fps >= 5 && fps <= 240)
      g_frame_interval_us = 1000000 / fps;
  } else if (strcmp(k, "new-window-policy") == 0) {
    g_popups_as_tabs = strcmp(v, "external") != 0;
    g_links_as_tabs = strcmp(v, "tabs") == 0;
  } else if (strcmp(k, "transparent") == 0) {
    if (g_transparent != truthy(v)) {
      g_transparent = truthy(v);
      for (int i = 0; i < MAX_TABS; i++)
        if (g_tabs[i])
          tab_apply_transparency(g_tabs[i]);
    }
  }
}

static void op_set_prefs(const char *text) {
  char **lines = g_strsplit(text, "\n", -1);
  for (int i = 0; lines[i]; i++) {
    char *eq = strchr(lines[i], '=');
    if (!eq)
      continue;
    *eq = 0;
    apply_pref(g_strstrip(lines[i]), eq + 1);
  }
  g_strfreev(lines);
}

/* ------------------------------------------------------------------------ */
/* control-plane receive                                                    */

static int read_exact(int fd, void *buf, size_t n) {
  uint8_t *p = buf;
  while (n > 0) {
    ssize_t r = read(fd, p, n);
    if (r < 0 && errno == EINTR)
      continue;
    if (r <= 0)
      return -1;
    p += r;
    n -= (size_t)r;
  }
  return 0;
}

static int32_t geti(const uint8_t *p, int idx) {
  int32_t v;
  memcpy(&v, p + 4 * idx, 4);
  return v;
}

static char *dup_str(const uint8_t *p, uint32_t n) { return g_strndup((const char *)p, n); }

static void handle(uint8_t op, const uint8_t *pl, uint32_t len) {
  WebKitWebView *view = g_active ? g_active->view : NULL;
  switch (op) {
  case ZURF_OP_MOUSE_MOVE: /* only drags: hovering over a streaming answer isn't interaction */
    if (len >= 12 && (geti(pl, 2) & (ZURF_MOD_BUTTON_LEFT | ZURF_MOD_BUTTON_MIDDLE | ZURF_MOD_BUTTON_RIGHT)))
      input_boost(g_active ? g_active->wview : NULL);
    break;
  case ZURF_OP_RESIZE:
  case ZURF_OP_MOUSE_BUTTON:
  case ZURF_OP_MOUSE_WHEEL:
  case ZURF_OP_SCROLL:
  case ZURF_OP_KEY:
  case ZURF_OP_KEY_NATIVE:
  case ZURF_OP_TEXT:
  case ZURF_OP_INSERT_TEXT:
  case ZURF_OP_EDIT:
  case ZURF_OP_IME_PREEDIT:
  case ZURF_OP_IME_COMMIT:
    input_boost(g_active ? g_active->wview : NULL);
    break;
  default:
    break;
  }
  switch (op) {
  case ZURF_OP_NAVIGATE:
    if (view) {
      char *url = dup_str(pl, len);
      webkit_web_view_load_uri(view, url);
      g_free(url);
    }
    break;
  case ZURF_OP_RELOAD:
    if (view)
      webkit_web_view_reload(view);
    break;
  case ZURF_OP_RELOAD_BYPASS:
    if (view)
      webkit_web_view_reload_bypass_cache(view);
    break;
  case ZURF_OP_STOP:
    if (view)
      webkit_web_view_stop_loading(view);
    break;
  case ZURF_OP_GO_BACK:
    if (view)
      webkit_web_view_go_back(view);
    break;
  case ZURF_OP_GO_FORWARD:
    if (view)
      webkit_web_view_go_forward(view);
    break;
  case ZURF_OP_RESIZE:
    if (len >= 8)
      op_resize(geti(pl, 0), geti(pl, 1));
    break;
  case ZURF_OP_SET_SCALE:
    if (len >= 4)
      op_set_scale(geti(pl, 0));
    break;
  case ZURF_OP_MOUSE_MOVE:
    if (len >= 12)
      op_mouse_move(geti(pl, 0), geti(pl, 1), geti(pl, 2));
    break;
  case ZURF_OP_MOUSE_LEAVE:
    op_mouse_leave();
    break;
  case ZURF_OP_MOUSE_BUTTON:
    if (len >= 24)
      op_mouse_button(geti(pl, 0), geti(pl, 1), geti(pl, 2), geti(pl, 3), geti(pl, 4), geti(pl, 5));
    break;
  case ZURF_OP_MOUSE_WHEEL:
    /* Zurf: notches*120, +dy = up */
    if (len >= 16)
      scroll(geti(pl, 0), geti(pl, 1), geti(pl, 2) / 120.0, geti(pl, 3) / 120.0, 0);
    break;
  case ZURF_OP_SCROLL:
    /* Qt conventions, +dy = up. precise: pixels*100 — WebKit scales precise
     * deltas by 2.5, undo it so a touchpad moves content 1:1. Otherwise
     * angle units*100 (120 per notch) → WebKit wheel steps. */
    if (len >= 20) {
      int precise = geti(pl, 4);
      double k = precise ? 100.0 * 2.5 : 100.0 * 120.0;
      scroll(geti(pl, 0), geti(pl, 1), geti(pl, 2) / k, geti(pl, 3) / k, precise);
    }
    break;
  case ZURF_OP_KEY:
    if (len >= 16)
      op_key_vk(geti(pl, 0), geti(pl, 1), geti(pl, 2));
    break;
  case ZURF_OP_KEY_NATIVE:
    if (len >= 16)
      key_event((guint)geti(pl, 0), (guint)geti(pl, 1), geti(pl, 2), map_mods(geti(pl, 3)));
    break;
  case ZURF_OP_TEXT: {
    char *t = dup_str(pl, len);
    op_text(t);
    g_free(t);
    break;
  }
  case ZURF_OP_INSERT_TEXT:
    if (view) {
      char *t = dup_str(pl, len);
      webkit_web_view_execute_editing_command_with_argument(view, "InsertText", t);
      g_free(t);
    }
    break;
  case ZURF_OP_EDIT:
    if (view) {
      char *cmd = dup_str(pl, len);
      webkit_web_view_execute_editing_command(view, cmd);
      g_free(cmd);
    }
    break;
  case ZURF_OP_EVAL_JS:
    if (view) {
      char *js = dup_str(pl, len);
      webkit_web_view_evaluate_javascript(view, js, -1, NULL, NULL, NULL, NULL, NULL);
      g_free(js);
    }
    break;
  case ZURF_OP_EVAL_JS_RET:
    if (len >= 4) {
      int32_t req = geti(pl, 0);
      if (view) {
        char *js = dup_str(pl + 4, len - 4);
        webkit_web_view_evaluate_javascript(view, js, -1, NULL, NULL, NULL, on_eval_ret_js,
                                            (gpointer)(intptr_t)req);
        g_free(js);
      } else {
        send_event(ZURF_EV_JS_RESULT, &req, 4);
      }
    }
    break;
  case ZURF_OP_SET_VISIBLE:
    if (len >= 4) {
      g_visible = geti(pl, 0);
      tab_set_visible(g_active, g_visible);
      slots_visibility_changed();
    }
    break;
  case ZURF_OP_FOCUS:
    if (len >= 4)
      op_focus(geti(pl, 0));
    break;
  case ZURF_OP_COPY:
    if (view) {
      webkit_web_view_execute_editing_command(view, WEBKIT_EDITING_COMMAND_COPY);
      webkit_web_view_evaluate_javascript(view, "window.getSelection().toString()", -1, NULL,
                                          NULL, NULL, on_selection_js, NULL);
    }
    break;
  case ZURF_OP_TAB_NEW: {
    char *url = dup_str(pl, len);
    tab_new(url, 0);
    g_free(url);
    break;
  }
  case ZURF_OP_TAB_NEW_BACKGROUND: {
    char *url = dup_str(pl, len);
    tab_new(url, 1);
    g_free(url);
    break;
  }
  case ZURF_OP_TAB_CLOSE:
    if (len >= 4)
      tab_close(geti(pl, 0));
    break;
  case ZURF_OP_TAB_SWITCH:
    if (len >= 4) {
      tab_t *t = tab_find(geti(pl, 0));
      if (t)
        tab_activate(t);
    }
    break;
  case ZURF_OP_FILE_CHOOSER_REPLY:
    if (len >= 4) {
      GObject *o = pending_take(geti(pl, 0));
      if (!o)
        break;
      WebKitFileChooserRequest *req = WEBKIT_FILE_CHOOSER_REQUEST(o);
      char *list = dup_str(pl + 4, len - 4);
      char **files = g_strsplit(list, "\n", -1);
      /* drop empties */
      int n = 0;
      for (int i = 0; files[i]; i++)
        if (files[i][0])
          files[n++] = files[i];
        else
          g_free(files[i]);
      files[n] = NULL;
      if (n > 0)
        webkit_file_chooser_request_select_files(req, (const gchar *const *)files);
      else
        webkit_file_chooser_request_cancel(req);
      g_strfreev(files);
      g_free(list);
      g_object_unref(o);
    }
    break;
  case ZURF_OP_PERMISSION_REPLY:
    if (len >= 8) {
      GObject *o = pending_take(geti(pl, 0));
      if (!o)
        break;
      if (geti(pl, 1))
        webkit_permission_request_allow(WEBKIT_PERMISSION_REQUEST(o));
      else
        webkit_permission_request_deny(WEBKIT_PERMISSION_REQUEST(o));
      g_object_unref(o);
    }
    break;
  case ZURF_OP_FIND:
    if (len >= 4) {
      char *t = dup_str(pl + 4, len - 4);
      op_find(geti(pl, 0), t);
      g_free(t);
    }
    break;
  case ZURF_OP_CLIPBOARD_SET:
    op_clipboard_set(pl, len);
    break;
  case ZURF_OP_SET_PREFS: {
    char *t = dup_str(pl, len);
    op_set_prefs(t);
    g_free(t);
    break;
  }
  case ZURF_OP_DOWNLOAD_CANCEL:
    if (len >= 4)
      dl_cancel(geti(pl, 0));
    break;
  case ZURF_OP_SCRIPT_DIALOG_REPLY:
    if (len >= 8)
      for (int i = 0; i < MAX_PENDING; i++)
        if (g_dialogs[i].dlg && g_dialogs[i].id == geti(pl, 0)) {
          char *t = dup_str(pl + 8, len - 8);
          dialog_finish(&g_dialogs[i], geti(pl, 1), t);
          g_free(t);
          break;
        }
    break;
  case ZURF_OP_SET_ZOOM:
    if (len >= 4 && geti(pl, 0) >= 25 && geti(pl, 0) <= 500) {
      g_zoom = geti(pl, 0) / 100.0;
      for (int i = 0; i < MAX_TABS; i++)
        if (g_tabs[i])
          webkit_web_view_set_zoom_level(g_tabs[i]->view, g_zoom);
    }
    break;
  case ZURF_OP_IME_PREEDIT:
    if (len >= 4 && g_ime) {
      char *t = dup_str(pl + 4, len - 4);
      z_ime_set_preedit(g_ime, t, (guint)MAX(0, geti(pl, 0)));
      g_free(t);
    }
    break;
  case ZURF_OP_IME_COMMIT: {
    char *t = dup_str(pl, len);
    if (g_ime) {
      z_ime_set_preedit(g_ime, NULL, 0);
      g_signal_emit_by_name(g_ime, "committed", t);
    } else if (view) {
      webkit_web_view_execute_editing_command_with_argument(view, "InsertText", t);
    }
    g_free(t);
    break;
  }
  case ZURF_OP_SAVE_MEDIA: {
    char *t = dup_str(pl, len);
    op_save_media(t);
    g_free(t);
    break;
  }
  case ZURF_OP_DROP_FILES:
    if (len >= 8) {
      char *t = dup_str(pl + 8, len - 8);
      op_drop_files(geti(pl, 0), geti(pl, 1), t);
      g_free(t);
    }
    break;
  case ZURF_OP_DMABUF_RELEASE:
    if (len >= 4)
      op_dmabuf_release(geti(pl, 0));
    break;
  case ZURF_OP_SHUTDOWN:
    g_main_loop_quit(g_loop);
    break;
  default:
    break;
  }
}

static gboolean on_ctl_readable(GIOChannel *ch, GIOCondition cond, gpointer data) {
  (void)ch;
  (void)data;
  if (cond & (G_IO_HUP | G_IO_ERR)) {
    g_main_loop_quit(g_loop);
    return G_SOURCE_REMOVE;
  }
  zurf_msg_header h;
  if (read_exact(g_ctl, &h, sizeof(h)) != 0 || h.len > ZURF_MSG_MAX) {
    g_main_loop_quit(g_loop);
    return G_SOURCE_REMOVE;
  }
  uint8_t *payload = NULL;
  if (h.len > 0) {
    payload = g_malloc(h.len);
    if (read_exact(g_ctl, payload, h.len) != 0) {
      g_free(payload);
      g_main_loop_quit(g_loop);
      return G_SOURCE_REMOVE;
    }
  }
  handle(h.op, payload, h.len);
  g_free(payload);
  return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------------ */
/* GPU policy                                                               */

/* The integrated GPU: the one that drives the display (boot_vga=1), or
 * failing that the first Intel card; nouveau devices are skipped. Returns its render node and PCI slot.
 * On hybrid laptops the discrete card is often renderD128, i.e. the one
 * Mesa picks by default (WEBKIT_WEB_RENDER_DEVICE_FILE alone doesn't stop
 * that: verified via fdinfo, rendering landed on nouveau). */
static gboolean integrated_gpu(char **node, char **pci) {
  *node = *pci = NULL;
  GDir *dir = g_dir_open("/sys/class/drm", 0, NULL);
  if (!dir)
    return FALSE;
  char *intel = NULL;
  const char *name;
  while (!*node && (name = g_dir_read_name(dir))) {
    if (!g_str_has_prefix(name, "renderD"))
      continue;
    /* never nouveau: its Mesa driver is what crashed the web process */
    char *dpath = g_strdup_printf("/sys/class/drm/%s/device/driver", name);
    char *drv = g_file_read_link(dpath, NULL);
    gboolean is_nouveau = drv && g_str_has_suffix(drv, "/nouveau");
    g_free(drv);
    g_free(dpath);
    if (is_nouveau)
      continue;
    char *path = g_strdup_printf("/sys/class/drm/%s/device/boot_vga", name);
    char *vpath = g_strdup_printf("/sys/class/drm/%s/device/vendor", name);
    char *val = NULL, *vendor = NULL;
    if (g_file_get_contents(path, &val, NULL, NULL) && val[0] == '1')
      *node = g_strdup(name);
    else if (!intel && g_file_get_contents(vpath, &vendor, NULL, NULL) && g_str_has_prefix(vendor, "0x8086"))
      intel = g_strdup(name);
    g_free(val);
    g_free(vendor);
    g_free(path);
    g_free(vpath);
  }
  g_dir_close(dir);
  if (!*node)
    *node = g_steal_pointer(&intel);
  g_free(intel);
  if (!*node)
    return FALSE;
  char *link = g_strdup_printf("/sys/class/drm/%s/device", *node);
  char *real = realpath(link, NULL);
  g_free(link);
  if (real) {
    /* DRI_PRIME wants "pci-0000_00_02_0" for slot 0000:00:02.0 */
    char *slot = g_strdelimit(g_path_get_basename(real), ":.", '_');
    *pci = g_strdup_printf("pci-%s", slot);
    g_free(slot);
    free(real);
  }
  char *dev = g_strdup_printf("/dev/dri/%s", *node);
  g_free(*node);
  *node = dev;
  return TRUE;
}

/* WebKit's web process always creates an EGL context for compositing.
 *  - Software (no --gpu, or no integrated GPU): Mesa's software rasterizer,
 *    and Skia paints on the CPU (WEBKIT_SKIA_ENABLE_CPU_RENDERING). No GPU
 *    driver is loaded at all, so driver bugs (e.g. nouveau crashing on hybrid
 *    laptops) can't take the page down and a sleeping discrete GPU stays
 *    asleep.
 *  - --gpu: the context lives on the integrated GPU, and Skia paints there
 *    too (Ganesh). Painting on the CPU while compositing on the GPU, as
 *    earlier versions did, costs a CPU worker thread per frame plus a tile
 *    upload; measured on ChatGPT while typing: about a quarter less web
 *    process CPU with GPU painting. Setting WEBKIT_SKIA_ENABLE_CPU_RENDERING=1
 *    in the environment still forces CPU painting.
 * The environment is inherited by the WebKit child processes. */
static void configure_gpu(int use_gpu, const char *host_node, const char *modifiers) {
  g_unsetenv("DRI_PRIME");
  if (g_file_test("/usr/share/glvnd/egl_vendor.d/50_mesa.json", G_FILE_TEST_EXISTS))
    g_setenv("__EGL_VENDOR_LIBRARY_FILENAMES", "/usr/share/glvnd/egl_vendor.d/50_mesa.json", TRUE);
  if (!use_gpu) {
    g_setenv("WEBKIT_SKIA_ENABLE_CPU_RENDERING", "1", FALSE);
    g_setenv("LIBGL_ALWAYS_SOFTWARE", "1", TRUE);
    g_setenv("GALLIUM_DRIVER", "llvmpipe", TRUE);
    g_setenv("LP_NUM_THREADS", "0", FALSE); /* rasterize inline: fewer threads, less RAM */
    return;
  }
  char *node, *pci;
  if (!integrated_gpu(&node, &pci)) {
    fprintf(stderr, "prajna-engine: no integrated GPU found, using software rendering\n");
    configure_gpu(0, NULL, NULL);
    return;
  }
  /* Both are needed: WebKit's device for buffers, DRI_PRIME so Mesa's EGL
   * creates its context there and not on the first (discrete) card. */
  g_setenv("WEBKIT_WEB_RENDER_DEVICE_FILE", node, TRUE);
  if (pci)
    g_setenv("DRI_PRIME", pci, TRUE);
  /* the host samples our buffers only if it draws on the same GPU */
  if (host_node && modifiers && strcmp(host_node, node) == 0) {
    g_dmabuf_device = g_strdup(node);
    g_dmabuf_modifiers = g_strsplit(modifiers, ",", -1);
  }
  fprintf(stderr, "prajna-engine: GPU rendering on %s (%s)%s\n", node, pci ? pci : "?",
          g_dmabuf_device ? ", zero-copy frames" : "");
  g_free(node);
  g_free(pci);
}

/* ------------------------------------------------------------------------ */
/* main                                                                     */

static const char *arg_value(int argc, char **argv, const char *name) {
  size_t n = strlen(name);
  for (int i = 1; i < argc; i++)
    if (strncmp(argv[i], name, n) == 0 && argv[i][n] == '=')
      return argv[i] + n + 1;
  return NULL;
}

static int arg_flag(int argc, char **argv, const char *name) {
  for (int i = 1; i < argc; i++)
    if (strcmp(argv[i], name) == 0)
      return 1;
  return 0;
}

int main(int argc, char **argv) {
  const char *shm_path = arg_value(argc, argv, "--zurf-shm");
  const char *cache_dir = arg_value(argc, argv, "--zurf-cache");
  const char *url = arg_value(argc, argv, "--zurf-url");
  const char *w_s = arg_value(argc, argv, "--zurf-w");
  const char *h_s = arg_value(argc, argv, "--zurf-h");
  const char *fd_s = arg_value(argc, argv, "--zurf-control-fd");
  const char *scale_s = arg_value(argc, argv, "--zurf-scale");
  const char *mem_s = arg_value(argc, argv, "--memory-limit-mb");
  const char *fps_s = arg_value(argc, argv, "--max-fps");
  if (fps_s && atoi(fps_s) >= 5 && atoi(fps_s) <= 240)
    g_frame_interval_us = 1000000 / atoi(fps_s);
  g_frame_events = arg_flag(argc, argv, "--zurf-frame-events");
  if (!shm_path || !cache_dir) {
    fprintf(stderr, "prajna-engine: missing --zurf-shm / --zurf-cache\n");
    return 2;
  }
  if (fd_s)
    g_ctl = atoi(fd_s);
  if (w_s && atoi(w_s) > 0)
    g_width = atoi(w_s);
  if (h_s && atoi(h_s) > 0)
    g_height = atoi(h_s);
  if (scale_s && atoi(scale_s) >= 50)
    g_scale = atoi(scale_s) / 100.0;

  int shm_fd = open(shm_path, O_RDWR | O_CLOEXEC);
  if (shm_fd < 0) {
    fprintf(stderr, "prajna-engine: cannot open %s\n", shm_path);
    return 2;
  }
  void *map = mmap(NULL, ZURF_SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
  close(shm_fd);
  if (map == MAP_FAILED) {
    fprintf(stderr, "prajna-engine: mmap failed\n");
    return 2;
  }
  g_shm = map;
  g_shm_pixels = (uint8_t *)map + sizeof(zurf_shm_header);

  configure_gpu(arg_flag(argc, argv, "--gpu") || truthy(g_getenv("PRAJNA_WEB_GPU")),
                arg_value(argc, argv, "--dmabuf-device"), arg_value(argc, argv, "--dmabuf-modifiers"));
  /* JavaScript interpreter only: chat sites' JIT tiers keep profiling and
   * compiler data in the malloc heap (measured on a logged-in ChatGPT:
   * ~150-200 MB less), at the cost of slower scripts. Inherited by the web
   * process through the environment. */
  if (arg_flag(argc, argv, "--no-jit"))
    g_setenv("JSC_useJIT", "0", TRUE);

  g_loop = g_main_loop_new(NULL, FALSE);
  g_downloads = g_ptr_array_new_with_free_func(dl_free);

  g_display = g_object_new(Z_TYPE_DISPLAY, NULL);
  GError *err = NULL;
  if (!wpe_display_connect(g_display, &err)) {
    fprintf(stderr, "prajna-engine: display connect failed: %s\n", err ? err->message : "?");
    return 1;
  }
  wpe_display_set_primary(g_display);

  /* Memory pressure. Every web/network process polls its own footprint
   * every 30 s against a limit (WebKit's default: the RAM size, at most
   * 3 GB) and, above the conservative fraction of it (default 0.33),
   * releases non-critical memory such as caches; above the strict one
   * (default 0.5) it releases memory aggressively, every poll. With
   * --memory-limit-mb the user's limit and earlier fractions apply. No kill
   * threshold is set (WebKit's default 0 = never): a process over the limit
   * keeps running, it is only trimmed harder. */
  int mem_mb = mem_s ? atoi(mem_s) : 0;
  if (mem_mb > 0) {
    WebKitMemoryPressureSettings *mp = webkit_memory_pressure_settings_new();
    webkit_memory_pressure_settings_set_memory_limit(mp, (guint)mem_mb);
    webkit_memory_pressure_settings_set_conservative_threshold(mp, 0.5);
    webkit_memory_pressure_settings_set_strict_threshold(mp, 0.75);
    g_context = g_object_new(WEBKIT_TYPE_WEB_CONTEXT, "memory-pressure-settings", mp, NULL);
    webkit_network_session_set_memory_pressure_settings(mp);
    webkit_memory_pressure_settings_free(mp);
  }
  if (!g_context)
    g_context = webkit_web_context_new();

  char *data_dir = g_build_filename(cache_dir, "data", NULL);
  char *cache_sub = g_build_filename(cache_dir, "cache", NULL);
  g_mkdir_with_parents(data_dir, 0700);
  g_session = webkit_network_session_new(data_dir, cache_sub);
  webkit_network_session_set_persistent_credential_storage_enabled(g_session, TRUE);
  WebKitCookieManager *cm = webkit_network_session_get_cookie_manager(g_session);
  char *cookies = g_build_filename(data_dir, "cookies.sqlite", NULL);
  webkit_cookie_manager_set_persistent_storage(cm, cookies, WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
  webkit_cookie_manager_set_accept_policy(cm, WEBKIT_COOKIE_POLICY_ACCEPT_NO_THIRD_PARTY);
  g_free(cookies);
  g_free(data_dir);
  g_free(cache_sub);
  g_signal_connect(g_session, "download-started", G_CALLBACK(on_download_started), NULL);

  webkit_web_context_set_cache_model(g_context, WEBKIT_CACHE_MODEL_DOCUMENT_BROWSER);

  g_settings = webkit_settings_new();
  webkit_settings_set_enable_page_cache(g_settings, FALSE); /* no bfcache bloat */
  webkit_settings_set_enable_media_stream(g_settings, TRUE);  /* voice input */
  webkit_settings_set_enable_webrtc(g_settings, TRUE);
  webkit_settings_set_enable_mediasource(g_settings, TRUE);
  webkit_settings_set_enable_encrypted_media(g_settings, FALSE);
  webkit_settings_set_enable_webgl(g_settings, FALSE); /* chat sites don't need it */
  webkit_settings_set_enable_2d_canvas_acceleration(g_settings, FALSE);
  webkit_settings_set_javascript_can_access_clipboard(g_settings, TRUE);
  webkit_settings_set_javascript_can_open_windows_automatically(g_settings, TRUE);
  webkit_settings_set_media_playback_requires_user_gesture(g_settings, FALSE);
  webkit_settings_set_enable_developer_extras(g_settings, FALSE);
  /* Popup closed → page hidden: throttle its JS timers hard. */
  set_feature("HiddenPageDOMTimerThrottling", TRUE);
  set_feature("HiddenPageDOMTimerThrottlingAutoIncreases", TRUE);
  /* Footprint: one web process for everything (pages, iframes, popups),
   * no process swap on cross-site navigation (which leaves the old process
   * cached), no back/forward cache. A chat widget has one page; the
   * isolation these buy a full browser isn't worth 2-4x the RAM here.
   * --multi-process restores WebKit's defaults. */
  if (!arg_flag(argc, argv, "--multi-process")) {
    set_feature("UsesSingleWebProcess", TRUE);
    set_feature("ProcessSwapOnCrossSiteNavigation", FALSE);
    set_feature("UsesBackForwardCache", FALSE);
    /* COOP forces a process swap on sites like ChatGPT, Gemini and Claude
     * and WebKit keeps the original ~75 MB process alive. None of them
     * need cross-origin isolation here (crossOriginIsolated is already
     * false), so one process is enough. */
    set_feature("CrossOriginOpenerPolicy", FALSE);
  }

  /* Known before the first tab exists: the preferences arrive only later, and
   * a page that is slow to start would keep the opaque white it was born
   * with until its first full repaint. */
  g_transparent = arg_flag(argc, argv, "--transparent");
  if (!tab_new(url && url[0] ? url : "about:blank", 0)) {
    fprintf(stderr, "prajna-engine: first tab creation failed\n");
    return 1;
  }

  GIOChannel *ch = g_io_channel_unix_new(g_ctl);
  g_io_channel_set_encoding(ch, NULL, NULL);
  g_io_add_watch(ch, G_IO_IN | G_IO_HUP | G_IO_ERR, on_ctl_readable, NULL);

  send_event(ZURF_EV_READY, NULL, 0);
  g_main_loop_run(g_loop);

  /* Orderly teardown so WebKit flushes cookies/local storage to disk. */
  for (int i = 0; i < MAX_TABS; i++)
    if (g_tabs[i])
      tab_close(g_tabs[i]->id);
  g_clear_object(&g_session);
  return 0;
}
