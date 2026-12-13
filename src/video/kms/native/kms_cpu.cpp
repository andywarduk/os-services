// KMS capture encoded on the CPU, for a display engine whose GPU has no VAAPI
// or NVENC, such as vc4 on a Raspberry Pi. Its scanout is a linear RGB buffer
// in system memory: each frame is read out of the dma-buf two rows at a
// time, the hardware cursor is drawn into those rows, and they are converted
// to I420, which OpenH264 encodes (openh264.h). The scanout is uncached
// memory, slow to read, so it is read once and goes nowhere but the I420
// planes. kms_capture.cpp holds the capture.
//
// OpenH264 encodes on a thread of its own, while the next pull copies and
// converts the next frame: one frame is in flight at a time, and the pull
// after it hands its access unit to the caller. OpenH264 cannot share one
// slice among threads, and the KVM needs one slice a frame (openh264.h), so
// this overlap is what spreads a frame over two cores.
//
// The compositor shows anything new by flipping to another framebuffer, so
// each pull first reads which framebuffer the CRTC shows, which takes a
// microsecond and no helper. While that is the framebuffer of the last
// frame and the cursor has not changed, the pull neither grabs nor reads
// the scanout. Two cases change the picture without that: a compositor
// that draws into the framebuffer it shows, as an X server can, and two
// flips between two pulls that land back on the same framebuffer. A
// recheck reads the scanout SETTLE after the last change, then each
// RECHECK, and encodes it when its pixels changed.
//
// A viewer needs a frame each KEEPALIVE even from a still desktop. That
// frame encodes the planes of the last one again, without a read of the
// scanout; on a still desktop, the encode is the only work left.

#include <errno.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <drm_fourcc.h>
}

#include "kms_capture.h"

#define LOG_MODULE "KMSCPU"
#include "log.h"
#include "openh264.h"
#include "stage_timer.h"

namespace {

// When a recheck reads the scanout after the last change: once, so that
// a change the framebuffer did not show is late by at most this.
constexpr auto SETTLE = std::chrono::seconds(1);
// The interval of the rechecks after that.
constexpr auto RECHECK = std::chrono::seconds(5);
// The longest the stream goes without a frame. The KVM's web page shows
// "Waiting for video from the KVM" after about 2 seconds without a frame,
// and then asks for a keyframe: a still desktop flickered between the two.
constexpr auto KEEPALIVE = std::chrono::seconds(1);

// Where red and blue sit in a pixel of the scanout. The 8-bit RGB formats
// differ only in their order; alpha, or the unused byte, is ignored.
struct Layout {
  int r, b;
};

bool layout_of(uint32_t fourcc, Layout &layout) {
  switch (fourcc) {
  case DRM_FORMAT_XRGB8888:
  case DRM_FORMAT_ARGB8888:
    layout = {2, 0};
    return true;
  case DRM_FORMAT_XBGR8888:
  case DRM_FORMAT_ABGR8888:
    layout = {0, 2};
    return true;
  default:
    return false;
  }
}

// One row of luma, BT.601 limited range as the GPU pipelines encode.
template <int R, int B>
void luma_row(const uint8_t *src, uint8_t *y, int width) {
  for (int x = 0; x < width; x++) {
    const uint8_t *p = src + 4 * x;
    y[x] = uint8_t((66 * p[R] + 129 * p[1] + 25 * p[B] + 128 + (16 << 8)) >> 8);
  }
}

// One row of each chroma plane from two rows of pixels, each sample from the
// mean of a 2x2 block.
template <int R, int B>
void chroma_row(const uint8_t *top, const uint8_t *bottom, uint8_t *u,
                uint8_t *v, int chroma_width) {
  for (int x = 0; x < chroma_width; x++) {
    const uint8_t *a = top + 8 * x;
    const uint8_t *c = bottom + 8 * x;
    int r = (a[R] + a[4 + R] + c[R] + c[4 + R] + 2) >> 2;
    int g = (a[1] + a[5] + c[1] + c[5] + 2) >> 2;
    int b = (a[B] + a[4 + B] + c[B] + c[4 + B] + 2) >> 2;
    u[x] = uint8_t((-38 * r - 74 * g + 112 * b + 128 + (128 << 8)) >> 8);
    v[x] = uint8_t((112 * r - 94 * g - 18 * b + 128 + (128 << 8)) >> 8);
  }
}

// Two rows of pixels into two rows of luma and one of each chroma plane.
template <int R, int B>
void convert_rows(const uint8_t *top, const uint8_t *bottom, uint8_t *luma,
                  uint8_t *u, uint8_t *v, int width) {
  luma_row<R, B>(top, luma, width);
  luma_row<R, B>(bottom, luma + width, width);
  chroma_row<R, B>(top, bottom, u, v, width / 2);
}

// Draws the premultiplied ARGB cursor at its CRTC position over a band of
// the frame: `rows` rows of `width` pixels, packed, the first of which is
// frame row `top`.
void draw_cursor(uint8_t *band, int width, int top, int rows, Layout layout,
                 const drmtap_cursor_info &cursor) {
  const int x0 = std::max(cursor.x, 0);
  const int y0 = std::max(cursor.y, top);
  const int x1 = std::min(cursor.x + int(cursor.width), width);
  const int y1 = std::min(cursor.y + int(cursor.height), top + rows);
  for (int y = y0; y < y1; y++) {
    const uint32_t *src =
        cursor.pixels + size_t(y - cursor.y) * cursor.width + (x0 - cursor.x);
    uint8_t *dst = band + size_t(y - top) * size_t(width) * 4 + size_t(x0) * 4;
    for (int x = x0; x < x1; x++, src++, dst += 4) {
      const uint32_t p = *src;
      const int a = int(p >> 24);
      if (a == 0)
        continue;
      const int keep = 255 - a;
      const int r = int((p >> 16) & 0xff), g = int((p >> 8) & 0xff),
                b = int(p & 0xff);
      dst[layout.r] = uint8_t(r + (dst[layout.r] * keep + 127) / 255);
      dst[1] = uint8_t(g + (dst[1] * keep + 127) / 255);
      dst[layout.b] = uint8_t(b + (dst[layout.b] * keep + 127) / 255);
    }
  }
}

// Holds the dma-buf CPU-readable for as long as it lives.
class DmaBufRead {
 public:
  explicit DmaBufRead(int fd) : fd(fd) { sync(DMA_BUF_SYNC_START); }
  ~DmaBufRead() { sync(DMA_BUF_SYNC_END); }
  DmaBufRead(const DmaBufRead &) = delete;
  DmaBufRead &operator=(const DmaBufRead &) = delete;

 private:
  void sync(uint64_t when) {
    struct dma_buf_sync s = {when | DMA_BUF_SYNC_READ};
    while (ioctl(fd, DMA_BUF_IOCTL_SYNC, &s) < 0 && (errno == EINTR || errno == EAGAIN)) {
    }
  }
  int fd;
};

// One frame's I420 planes, each plane packed at its width.
struct Planes {
  std::vector<uint8_t> y, u, v;
  bool operator==(const Planes &other) const {
    return y == other.y && u == other.u && v == other.v;
  }
};

// The thread that runs OpenH264. It holds at most one frame: submitted,
// encoding, then done until collected.
class EncodeThread {
 public:
  struct Result {
    std::vector<uint8_t> unit;
    bool key = false;
    uint64_t pts_us = 0;
    int error = 0;
  };

  EncodeThread(Openh264 &encoder, int width)
      : encoder(encoder), width(width), thread([this] { run(); }) {}
  ~EncodeThread() {
    {
      std::lock_guard<std::mutex> guard(lock);
      stopping = true;
    }
    changed.notify_all();
    thread.join();
  }
  EncodeThread(const EncodeThread &) = delete;
  EncodeThread &operator=(const EncodeThread &) = delete;

  // Starts encoding `planes`, which stay untouched until collected. Only
  // after the last frame was collected.
  void submit(Planes &planes, bool force_idr, uint64_t pts_us) {
    {
      std::lock_guard<std::mutex> guard(lock);
      job = &planes;
      job_idr = force_idr;
      job_pts_us = pts_us;
      state = State::Encoding;
    }
    changed.notify_all();
  }
  // Waits for the frame in flight. True, with its access unit, when there
  // was one.
  bool collect(Result &out) {
    std::unique_lock<std::mutex> guard(lock);
    changed.wait(guard, [this] { return state != State::Encoding; });
    if (state != State::Done)
      return false;
    std::swap(out, result);
    state = State::Free;
    return true;
  }
  // Waits until OpenH264 is not encoding, so that another thread may use it.
  // A finished frame stays for collect.
  void pause() {
    std::unique_lock<std::mutex> guard(lock);
    changed.wait(guard, [this] { return state != State::Encoding; });
  }

 private:
  enum class State { Free, Encoding, Done };

  void run() {
    std::unique_lock<std::mutex> guard(lock);
    for (;;) {
      changed.wait(guard, [this] { return stopping || state == State::Encoding; });
      if (stopping)
        return;
      Planes &planes = *job;
      const bool idr = job_idr;
      const uint64_t pts_us = job_pts_us;
      guard.unlock();
      Result done;
      done.pts_us = pts_us;
      done.error = encoder.encode_i420(
          planes.y.data(), width, planes.u.data(), planes.v.data(), width / 2, idr,
          pts_us, [&](const uint8_t *data, int size, bool key) {
            done.unit.assign(data, data + size);
            done.key = key;
          });
      guard.lock();
      result = std::move(done);
      state = State::Done;
      changed.notify_all();
    }
  }

  Openh264 &encoder;
  const int width;
  std::mutex lock;
  std::condition_variable changed;
  State state = State::Free;
  bool stopping = false;
  Planes *job = nullptr;
  bool job_idr = false;
  uint64_t job_pts_us = 0;
  Result result;
  // Last, so that it starts once everything it reads is built.
  std::thread thread;
};

struct CpuPipeline {
  KmsCapture capture;
  KmsCursor hw_cursor;
  Openh264 encoder;
  Layout layout = {};
  // The display's refresh rate, which caps the capture rate: a faster grab
  // finds the frame it already has.
  int refresh = 0;
  int kbs = 0;
  int fps = 0;
  // Two rows of the scanout, read out of uncached memory for the cursor and
  // the conversion, and two sets of I420 planes: one encoding, the other
  // taking the next frame.
  std::vector<uint8_t> band;
  Planes planes[2];
  int next_planes = 0;
  // What the last encoded frame showed, and when.
  uint32_t shown_fb = 0;
  drmtap_cursor_info shown_cursor = {};
  std::vector<uint32_t> shown_cursor_pixels;
  std::chrono::steady_clock::time_point shown_at;
  // When the scanout was last read, and whether that read was a recheck
  // that found the picture of the frame before it.
  std::chrono::steady_clock::time_point read_at;
  bool settled = false;
  // The last frame went without the cursor; the log says why once.
  bool cursor_missing = false;
  StageTimer stages{"cpu"};
  // Declared after what it uses, so that it stops first.
  std::unique_ptr<EncodeThread> encoding;
};

// The capture rate for a requested one: no faster than the display refreshes
// or OpenH264 budgets for.
int capped_fps(const CpuPipeline *self, int fps) {
  fps = std::min(fps, Openh264::kMaxFps);
  if (self->refresh > 0)
    fps = std::min(fps, self->refresh);
  return std::max(fps, 1);
}

// The refresh rate of the CRTC the capture follows, or 0 when unknown.
int refresh_of(const KmsCapture &capture) {
  drmtap_display displays[64] = {};
  const int count = capture.lib->list_displays(capture.ctx, displays, 64);
  for (int i = 0; i < count && i < 64; ++i) {
    if (displays[i].active &&
        (!capture.crtc_id || displays[i].crtc_id == capture.crtc_id))
      return int(displays[i].refresh_hz);
  }
  return 0;
}

// The scanout's pipeline needs a linear 8-bit RGB buffer of even size, which
// the CPU reads as it is.
KmsOpenFailure check_scanout(CpuPipeline *self, const drmtap_dmabuf_desc &desc) {
  if (!layout_of(desc.format, self->layout)) {
    log_open_error("scanout format " + std::to_string(desc.format) +
                   " is not 8-bit RGB, which the CPU pipeline reads");
    return KMS_FORMAT_UNSUPPORTED;
  }
  if (desc.modifier != DRM_FORMAT_MOD_LINEAR) {
    log_open_error("scanout modifier " + std::to_string(desc.modifier) +
                   " is not linear, which the CPU pipeline reads");
    return KMS_FORMAT_UNSUPPORTED;
  }
  if (desc.width % 2 || desc.height % 2) {
    log_open_error("scanout " + std::to_string(desc.width) + "x" +
                   std::to_string(desc.height) + " has an odd side, which I420 lacks");
    return KMS_FORMAT_UNSUPPORTED;
  }
  return self->capture.adopt(desc) ? KMS_OPENED : KMS_PIPELINE_FAILED;
}

// Reads the scanout into `planes` as I420, with the cursor drawn in. False
// when it cannot be mapped or is smaller than its geometry says.
template <int R, int B>
bool read_scanout(CpuPipeline *self, const drmtap_dmabuf_desc &desc,
                  const drmtap_cursor_info &cursor, Planes &planes) {
  const int width = self->capture.width;
  const int height = self->capture.height;
  const size_t row = size_t(width) * 4;
  const size_t stride = desc.pitches[0];
  const size_t span = desc.offsets[0] + stride * size_t(height - 1) + row;
  if (stride < row || span > self->capture.buffer_size) {
    LOG_ERROR("scanout of " + std::to_string(self->capture.buffer_size) +
              " bytes is too small for its geometry");
    return false;
  }
  void *mapped = mmap(nullptr, self->capture.buffer_size, PROT_READ, MAP_SHARED,
                      desc.dma_buf_fd, 0);
  if (mapped == MAP_FAILED) {
    LOG_ERROR(std::string("scanout mmap failed: ") + strerror(errno));
    return false;
  }
  {
    DmaBufRead read(desc.dma_buf_fd);
    const uint8_t *src = static_cast<const uint8_t *>(mapped) + desc.offsets[0];
    uint8_t *top = self->band.data();
    uint8_t *bottom = top + row;
    const int cursor_top = cursor.visible ? cursor.y - 1 : height;
    const int cursor_end = cursor.visible ? cursor.y + int(cursor.height) : 0;
    for (int y = 0; y < height; y += 2) {
      memcpy(top, src + size_t(y) * stride, row);
      memcpy(bottom, src + size_t(y + 1) * stride, row);
      if (y >= cursor_top && y < cursor_end)
        draw_cursor(top, width, y, 2, self->layout, cursor);
      const size_t chroma = size_t(y / 2) * size_t(width / 2);
      convert_rows<R, B>(top, bottom, planes.y.data() + size_t(y) * size_t(width),
                         planes.u.data() + chroma, planes.v.data() + chroma, width);
    }
  }
  munmap(mapped, self->capture.buffer_size);
  return true;
}

// The grab shows what the last encoded frame showed.
bool unchanged(const CpuPipeline *self, uint32_t fb,
               const drmtap_cursor_info &cursor) {
  const drmtap_cursor_info &shown = self->shown_cursor;
  if (fb != self->shown_fb || cursor.visible != shown.visible)
    return false;
  if (!cursor.visible)
    return true;
  return cursor.x == shown.x && cursor.y == shown.y &&
         cursor.width == shown.width && cursor.height == shown.height &&
         std::equal(self->shown_cursor_pixels.begin(),
                    self->shown_cursor_pixels.end(), cursor.pixels);
}

void remember(CpuPipeline *self, uint32_t fb, const drmtap_cursor_info &cursor) {
  self->shown_fb = fb;
  self->shown_cursor = cursor;
  self->shown_cursor.pixels = nullptr;
  if (cursor.visible && cursor.pixels)
    self->shown_cursor_pixels.assign(
        cursor.pixels, cursor.pixels + size_t(cursor.width) * cursor.height);
  else
    self->shown_cursor_pixels.clear();
  self->shown_at = std::chrono::steady_clock::now();
}

// A recheck is due SETTLE after the read that last found a change, then
// each RECHECK.
bool recheck_due(const CpuPipeline *self, std::chrono::steady_clock::time_point now) {
  return now - self->read_at >= (self->settled ? RECHECK : SETTLE);
}

} // namespace

extern "C" {

// Opens a capture on `device` and builds the whole pipeline behind it. On
// failure returns nullptr and stores why in `failure` (a KmsOpenFailure).
// `encoder_name` is "openh264", the only encoder this pipeline has.
void *kms_cpu_new_encoder(const char *device, uint32_t connector_id,
                          const char *encoder_name, int32_t framerate,
                          int32_t kbs, int32_t gop, int32_t *failure) {
  (void)gop;  // OpenH264 adds no IDR of its own (openh264.h).
  if (!encoder_name || strcmp(encoder_name, "openh264") != 0) {
    *failure = KMS_ENCODER_UNAVAILABLE;
    return nullptr;
  }
  auto self = new CpuPipeline();
  self->kbs = kbs;

  KmsFrame first;
  *failure = self->capture.open(device, connector_id, first);
  if (*failure != KMS_OPENED) {
    delete self;
    return nullptr;
  }
  *failure = check_scanout(self, first.desc);
  self->capture.release(first);
  if (*failure == KMS_OPENED) {
    self->refresh = refresh_of(self->capture);
    self->fps = capped_fps(self, framerate);
    if (!self->encoder.open(self->capture.width, self->capture.height, self->fps, kbs))
      *failure = KMS_ENCODER_UNAVAILABLE;
  }
  if (*failure != KMS_OPENED) {
    delete self;
    return nullptr;
  }
  const size_t pixels = size_t(self->capture.width) * size_t(self->capture.height);
  self->band.resize(size_t(self->capture.width) * 4 * 2);
  for (Planes &planes : self->planes) {
    planes.y.resize(pixels);
    planes.u.resize(pixels / 4);
    planes.v.resize(pixels / 4);
  }
  self->encoding = std::make_unique<EncodeThread>(self->encoder, self->capture.width);
  self->hw_cursor.open(device, self->capture.crtc_id);
  self->capture.start_pacing(self->fps);
  forget_open_errors();
  return self;
}

int32_t kms_cpu_dimensions(void *handle, int32_t *width, int32_t *height) {
  auto self = static_cast<CpuPipeline *>(handle);
  *width = self->capture.width;
  *height = self->capture.height;
  return 0;
}

// OpenH264 changes its bitrate and frame rate in place, between two frames.
int32_t kms_cpu_set_rate(void *handle, int32_t framerate, int32_t kbs) {
  auto self = static_cast<CpuPipeline *>(handle);
  if (framerate <= 0 || kbs <= 0)
    return -1;
  self->kbs = kbs;
  self->fps = capped_fps(self, framerate);
  self->capture.set_pacing(self->fps);
  self->encoding->pause();
  self->encoder.set_rate(self->fps, kbs);
  return 0;
}

int32_t kms_cpu_next(void *handle, KmsPacketCallback callback, const void *obj,
                     int32_t force_idr) {
  auto self = static_cast<CpuPipeline *>(handle);
  self->stages.begin_frame();
  self->capture.wait_for_frame();
  self->stages.mark(StageTimer::PACE);

  // A cursor that cannot be read leaves the frame without it, and the stream
  // goes on.
  drmtap_cursor_info cursor = {};
  int ret = self->hw_cursor.read(self->capture, cursor);
  if (ret < 0 && !self->cursor_missing)
    LOG_ERROR("cursor query failed: " + std::to_string(ret));
  self->cursor_missing = ret < 0;
  if (ret < 0 || !cursor.pixels)
    cursor = {};
  self->stages.mark(StageTimer::CURSOR);

  // The scanout is grabbed only when it may hold something new. Without the
  // CRTC's framebuffer, every pull grabs to learn it.
  const auto now = std::chrono::steady_clock::now();
  const bool recheck = recheck_due(self, now);
  uint32_t fb = self->capture.scanout_fb();
  KmsFrame grabbed;
  bool held = false;
  if (!fb || force_idr || recheck || !unchanged(self, fb, cursor)) {
    int32_t pull = self->capture.grab(grabbed);
    if (pull != KMS_PULL_ENCODED)
      return pull;
    // A tiled framebuffer cannot be read as it is; the reopen says so.
    if (grabbed.desc.modifier != DRM_FORMAT_MOD_LINEAR) {
      self->capture.release(grabbed);
      return KMS_PULL_SCANOUT_CHANGED;
    }
    held = true;
    fb = grabbed.desc.fb_id;
  }
  self->stages.mark(StageTimer::GRAB);

  const bool changed = held && !unchanged(self, fb, cursor);
  const bool fresh = held && (force_idr || changed || recheck);
  const bool keepalive = now - self->shown_at >= KEEPALIVE;
  Planes &planes = self->planes[self->next_planes];
  // The planes to encode: the fresh read, or the last frame's again.
  Planes *job = nullptr;
  const uint64_t pts_us =
      std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
  if (fresh) {
    const bool read = self->layout.r == 2
                          ? read_scanout<2, 0>(self, grabbed.desc, cursor, planes)
                          : read_scanout<0, 2>(self, grabbed.desc, cursor, planes);
    self->capture.release(grabbed);
    if (!read)
      return -4;
    self->read_at = now;
    // A recheck compares with the frame before it, whose planes the encoder
    // only reads. The first one that finds no change makes the next wait
    // RECHECK.
    bool same = false;
    if (!force_idr && !changed) {
      same = planes == self->planes[self->next_planes ^ 1];
      self->settled = same;
    } else if (changed) {
      self->settled = false;
    }
    if (!same || keepalive)
      job = &planes;
    self->stages.mark(StageTimer::DRAW);
  } else {
    if (held)
      self->capture.release(grabbed);
    if (keepalive)
      job = &self->planes[self->next_planes ^ 1];
  }

  // The frame in flight goes out first, so frames keep their order.
  EncodeThread::Result done;
  const bool collected = self->encoding->collect(done);
  if (collected && done.error != 0) {
    LOG_ERROR("OpenH264 encode failed: " + std::to_string(done.error));
    return -8;
  }
  const bool delivered = collected && !done.unit.empty();
  if (delivered)
    callback(done.unit.data(), int32_t(done.unit.size()), done.key ? 1 : 0,
             done.pts_us, obj);
  self->stages.mark(StageTimer::ENCODE);

  if (job) {
    // The caller asked for this keyframe before it saw the one going out
    // now, which answers it.
    const bool idr = force_idr && !(delivered && done.key);
    self->encoding->submit(*job, idr, pts_us);
    if (job == &planes)
      self->next_planes ^= 1;
    remember(self, fb, cursor);
  }
  if (!delivered)
    return KMS_PULL_IDLE;
  self->stages.end_frame();
  return KMS_PULL_ENCODED;
}

// The encoder the pipeline opened.
const char *kms_cpu_encoder_name(void *) { return "openh264"; }

void kms_cpu_destroy(void *handle) { delete static_cast<CpuPipeline *>(handle); }

} // extern "C"
