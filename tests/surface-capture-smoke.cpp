/** @fileoverview Exercises native Wayland capture with synthetic state. */
#include "surface-capture-smoke.hpp"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"

#include <wayland-client.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace {
enum class CleanupCall {
  Frame,
  Session,
  Source,
  Output,
  OutputSourceManager,
  CaptureManager,
  Buffer,
  Pool,
  Shm,
  Registry,
  Display,
};

std::array<CleanupCall, 12> cleanupCalls;
std::size_t cleanupCallCount = 0;
bool recordingCleanup = false;

/** Records one cleanup call while the lifecycle test is active. */
template <CleanupCall Call, typename Proxy> void recordCleanup(Proxy *) {
  if (cleanupCallCount < cleanupCalls.size())
    cleanupCalls[cleanupCallCount++] = Call;
}
} // namespace

/** Records or forwards frame destruction. */
void recordFrameDestroy(ext_image_copy_capture_frame_v1 *proxy) {
  if (recordingCleanup)
    recordCleanup<CleanupCall::Frame>(proxy);
  else
    ::ext_image_copy_capture_frame_v1_destroy(proxy);
}
/** Records or forwards session destruction. */
void recordSessionDestroy(ext_image_copy_capture_session_v1 *proxy) {
  if (recordingCleanup)
    recordCleanup<CleanupCall::Session>(proxy);
  else
    ::ext_image_copy_capture_session_v1_destroy(proxy);
}
/** Records or forwards source destruction. */
void recordSourceDestroy(ext_image_capture_source_v1 *proxy) {
  if (recordingCleanup)
    recordCleanup<CleanupCall::Source>(proxy);
  else
    ::ext_image_capture_source_v1_destroy(proxy);
}
/** Records or forwards output release. */
void recordOutputRelease(wl_output *proxy) {
  if (recordingCleanup)
    recordCleanup<CleanupCall::Output>(proxy);
  else
    ::wl_output_release(proxy);
}
/** Records or forwards output-source-manager destruction. */
void recordOutputSourceManagerDestroy(
    ext_output_image_capture_source_manager_v1 *proxy) {
  if (recordingCleanup)
    recordCleanup<CleanupCall::OutputSourceManager>(proxy);
  else
    ::ext_output_image_capture_source_manager_v1_destroy(proxy);
}
/** Records or forwards capture-manager destruction. */
void recordCaptureManagerDestroy(ext_image_copy_capture_manager_v1 *proxy) {
  if (recordingCleanup)
    recordCleanup<CleanupCall::CaptureManager>(proxy);
  else
    ::ext_image_copy_capture_manager_v1_destroy(proxy);
}
/** Records or forwards buffer destruction. */
void recordBufferDestroy(wl_buffer *proxy) {
  if (recordingCleanup)
    recordCleanup<CleanupCall::Buffer>(proxy);
  else
    ::wl_buffer_destroy(proxy);
}
/** Records or forwards pool destruction. */
void recordPoolDestroy(wl_shm_pool *proxy) {
  if (recordingCleanup)
    recordCleanup<CleanupCall::Pool>(proxy);
  else
    ::wl_shm_pool_destroy(proxy);
}
/** Records or forwards shared-memory destruction. */
void recordShmDestroy(wl_shm *proxy) {
  if (recordingCleanup)
    recordCleanup<CleanupCall::Shm>(proxy);
  else
    ::wl_shm_destroy(proxy);
}
/** Records or forwards registry destruction. */
void recordRegistryDestroy(wl_registry *proxy) {
  if (recordingCleanup)
    recordCleanup<CleanupCall::Registry>(proxy);
  else
    ::wl_registry_destroy(proxy);
}
/** Records or forwards display disconnection. */
void recordDisplayDisconnect(wl_display *proxy) {
  if (recordingCleanup)
    recordCleanup<CleanupCall::Display>(proxy);
  else
    ::wl_display_disconnect(proxy);
}

#define ext_image_copy_capture_frame_v1_destroy recordFrameDestroy
#define ext_image_copy_capture_session_v1_destroy recordSessionDestroy
#define ext_image_capture_source_v1_destroy recordSourceDestroy
#define wl_output_release recordOutputRelease
#define ext_output_image_capture_source_manager_v1_destroy                     \
  recordOutputSourceManagerDestroy
#define ext_image_copy_capture_manager_v1_destroy recordCaptureManagerDestroy
#define wl_buffer_destroy recordBufferDestroy
#define wl_shm_pool_destroy recordPoolDestroy
#define wl_shm_destroy recordShmDestroy
#define wl_registry_destroy recordRegistryDestroy
#define wl_display_disconnect recordDisplayDisconnect
#include "surface-capture.cpp"
#undef ext_image_copy_capture_frame_v1_destroy
#undef ext_image_copy_capture_session_v1_destroy
#undef ext_image_capture_source_v1_destroy
#undef wl_output_release
#undef ext_output_image_capture_source_manager_v1_destroy
#undef ext_image_copy_capture_manager_v1_destroy
#undef wl_buffer_destroy
#undef wl_shm_pool_destroy
#undef wl_shm_destroy
#undef wl_registry_destroy
#undef wl_display_disconnect

/** Runs the native capture cleanup lifecycle check. */
bool runWaylandCleanupChecks() {
  cleanupCallCount = 0;
  recordingCleanup = true;
  {
    CaptureState state;
    state.display = reinterpret_cast<wl_display *>(1);
    state.registry = reinterpret_cast<wl_registry *>(2);
    state.shm = reinterpret_cast<wl_shm *>(3);
    state.outputSourceManager =
        reinterpret_cast<ext_output_image_capture_source_manager_v1 *>(5);
    for (const auto handle : {4, 12}) {
      auto output = std::make_unique<OutputInfo>();
      output->output =
          reinterpret_cast<wl_output *>(static_cast<std::uintptr_t>(handle));
      state.outputs.push_back(std::move(output));
    }
    state.captureManager =
        reinterpret_cast<ext_image_copy_capture_manager_v1 *>(6);
    state.source = reinterpret_cast<ext_image_capture_source_v1 *>(7);
    state.session = reinterpret_cast<ext_image_copy_capture_session_v1 *>(8);
    state.frame = reinterpret_cast<ext_image_copy_capture_frame_v1 *>(9);
    state.buffer = reinterpret_cast<wl_buffer *>(10);
    state.pool = reinterpret_cast<wl_shm_pool *>(11);
  }
  recordingCleanup = false;
  constexpr std::array expected{
      CleanupCall::Frame,          CleanupCall::Session,
      CleanupCall::Source,         CleanupCall::Output,
      CleanupCall::Output,         CleanupCall::OutputSourceManager,
      CleanupCall::CaptureManager, CleanupCall::Buffer,
      CleanupCall::Pool,           CleanupCall::Shm,
      CleanupCall::Registry,       CleanupCall::Display,
  };
  if (cleanupCallCount != expected.size() || cleanupCalls != expected)
    return false;

  // Constraint re-announcements mark constraintsDone=false until sessionDone()
  // so updates split across Wayland reads wait for the full batch, and replace
  // the constraint set regardless of event order.
  CaptureState state;
  sessionBufferSize(&state, nullptr, 1920, 1080);
  sessionShmFormat(&state, nullptr, WL_SHM_FORMAT_ARGB8888);
  sessionDone(&state, nullptr);
  if (!state.constraintsDone || state.constraintsChanged ||
      state.shmFormats != std::vector<uint32_t>{WL_SHM_FORMAT_ARGB8888})
    return false;

  // Same-size update split across reads: read 1 brings buffer_size, read 2
  // brings shm_format + done.
  sessionBufferSize(&state, nullptr, 1920, 1080);
  if (!state.constraintsChanged || state.constraintsDone ||
      !state.shmFormats.empty())
    return false;
  sessionShmFormat(&state, nullptr, WL_SHM_FORMAT_XRGB8888);
  if (state.constraintsDone)
    return false;
  sessionDone(&state, nullptr);
  if (!state.constraintsDone || !state.constraintsChanged ||
      state.shmFormats != std::vector<uint32_t>{WL_SHM_FORMAT_XRGB8888})
    return false;

  // Format-first re-announcement replaces the format set.
  state.constraintsChanged = false;
  sessionShmFormat(&state, nullptr, WL_SHM_FORMAT_ABGR8888);
  sessionBufferSize(&state, nullptr, 2560, 1440);
  if (state.constraintsDone)
    return false;
  sessionDone(&state, nullptr);
  if (!state.constraintsDone || !state.constraintsChanged ||
      state.width != 2560 || state.height != 1440 ||
      state.shmFormats != std::vector<uint32_t>{WL_SHM_FORMAT_ABGR8888})
    return false;

  // sessionStopped mid-update unblocks waiting callers cleanly.
  sessionBufferSize(&state, nullptr, 1280, 720);
  if (state.constraintsDone)
    return false;
  sessionStopped(&state, nullptr);
  if (!state.stopped || !state.constraintsDone)
    return false;

  // wlr-screencopy frame callbacks populate size, stride, flags, and readiness.
  CaptureState scState;
  screencopyBuffer(&scState, nullptr, WL_SHM_FORMAT_XRGB8888, 2880, 1800,
                   2880 * 4);
  if (!scState.screencopyBufferDone || scState.width != 2880 ||
      scState.height != 1800 || scState.screencopyStride != 2880 * 4 ||
      scState.shmFormats != std::vector<uint32_t>{WL_SHM_FORMAT_XRGB8888})
    return false;
  screencopyFlags(&scState, nullptr, ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT);
  screencopyReady(&scState, nullptr, 0, 1, 2);
  if (!scState.frameDone || !scState.frameReady ||
      scState.screencopyFlags != ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT)
    return false;

  // niri focused-output + workspaces + floating window parsing.
  const QByteArray niriOutput = R"({
    "name": "eDP-1",
    "modes": [{"width": 2880, "height": 1800, "refresh_rate": 120001}],
    "current_mode": 0,
    "logical": {"x": 0, "y": 0, "width": 1440, "height": 900, "scale": 2.0, "transform": "Normal"}
  })";
  const QByteArray niriWorkspaces = R"([
    {"id": 1, "output": "eDP-1", "is_active": false, "is_focused": false},
    {"id": 2, "output": "eDP-1", "is_active": true, "is_focused": true}
  ])";
  MonitorInfo niriMonitor;
  QString niriError;
  if (!parseNiriMonitor(niriOutput, niriWorkspaces, niriMonitor, niriError))
    return false;
  if (niriMonitor.name != QStringLiteral("eDP-1") ||
      niriMonitor.geometry != QRect(0, 0, 1440, 900) ||
      niriMonitor.pixelSize != QSize(2880, 1800) || niriMonitor.scale != 2.0 ||
      niriMonitor.workspaceId != 2)
    return false;

  const QByteArray niriWindows = R"([
    {"id": 10, "title": "Tiled", "app_id": "ghostty", "workspace_id": 2, "is_floating": false,
     "layout": {"window_size": [700, 850], "tile_pos_in_workspace_view": null, "window_offset_in_tile": [2.0, 2.0]}},
    {"id": 11, "title": "Floating", "app_id": "omasnap", "workspace_id": 2, "is_floating": true,
     "layout": {"window_size": [300, 200], "tile_pos_in_workspace_view": [100.0, 50.0], "window_offset_in_tile": [2.0, 3.0]}},
    {"id": 12, "title": "OtherWS", "app_id": "omasnap", "workspace_id": 1, "is_floating": true,
     "layout": {"window_size": [300, 200], "tile_pos_in_workspace_view": [10.0, 10.0], "window_offset_in_tile": [0.0, 0.0]}}
  ])";
  const QVector<WindowTarget> targets =
      parseNiriWindows(niriWindows, niriMonitor);
  return targets.size() == 1 &&
         targets.front().stableId == QStringLiteral("11") &&
         targets.front().rect == QRect(102, 53, 300, 200) &&
         targets.front().appClass == QStringLiteral("omasnap");
}

bool runWaylandPackedCaptureChecks(QString &error) {
  if (preferredShmFormat({WL_SHM_FORMAT_XBGR2101010, WL_SHM_FORMAT_XRGB8888}) !=
      WL_SHM_FORMAT_XRGB8888) {
    error = QStringLiteral("Wayland capture no longer prefers 8-bit buffers");
    return false;
  }

  struct PackedFrame {
    uint32_t format;
    // Red, green, blue and mixed, packed according to the wl_shm format.
    std::array<uint32_t, 4> pixels;
    QColor mixed;
    QImage::Format outputFormat;
  };
  const std::array frames{
      PackedFrame{WL_SHM_FORMAT_XBGR2101010,
                  {0x000003ff, 0x000ffc00, 0x3ff00000, 0x000803ff},
                  QColor(255, 128, 0), QImage::Format_RGB32},
      PackedFrame{WL_SHM_FORMAT_XRGB2101010,
                  {0x3ff00000, 0x000ffc00, 0x000003ff, 0x3ff80000},
                  QColor(255, 128, 0), QImage::Format_RGB32},
      PackedFrame{WL_SHM_FORMAT_ABGR2101010,
                  {0xc00003ff, 0xc00ffc00, 0xfff00000, 0x40000155},
                  QColor(255, 0, 0, 85), QImage::Format_ARGB32_Premultiplied},
      PackedFrame{WL_SHM_FORMAT_ARGB2101010,
                  {0xfff00000, 0xc00ffc00, 0xc00003ff, 0x55500000},
                  QColor(255, 0, 0, 85), QImage::Format_ARGB32_Premultiplied},
  };
  for (const auto &frame : frames) {
    if (preferredShmFormat({WL_SHM_FORMAT_RGB565, frame.format}) != frame.format) {
      error = QStringLiteral("Wayland capture rejected packed 10-bit format %1")
                  .arg(frame.format);
      return false;
    }

    CaptureState state;
    state.bufferFormat = frame.format;
    state.bufferWidth = 2;
    state.bufferHeight = 2;
    state.memorySize = sizeof(frame.pixels);
    state.memory = mmap(nullptr, state.memorySize, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (state.memory == MAP_FAILED) {
      error = QStringLiteral("Could not map synthetic packed pixels");
      return false;
    }
    std::memcpy(state.memory, frame.pixels.data(), state.memorySize);
    const QImage copied = copyCapturedImage(state);
    const QImage taken = takeCapturedImage(state);
    for (const QImage *image : {&copied, &taken}) {
      if (image->format() != frame.outputFormat || image->size() != QSize(2, 2) ||
          image->pixelColor(0, 0) != QColor(Qt::red) ||
          image->pixelColor(1, 0) != QColor(Qt::green) ||
          image->pixelColor(0, 1) != QColor(Qt::blue) ||
          image->pixelColor(1, 1) != frame.mixed) {
        error = QStringLiteral("Incorrect pixels for packed capture format %1")
                    .arg(frame.format);
        return false;
      }
    }
  }
  return true;
}
