/** @fileoverview Multi-format Wayland image clipboard server (ext-data-control-v1). */
#include "clipboard.hpp"
#include "capture.hpp"

#include "ext-data-control-v1-client-protocol.h"

#include <QBuffer>
#include <QImage>
#include <QImageReader>
#include <QPainter>

#include <wayland-client.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <poll.h>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
constexpr std::size_t kMaxConcurrentTransfers = 32;
constexpr auto kTransferStallTimeout = std::chrono::seconds(10);
constexpr auto kCancelledDrainTimeout = std::chrono::seconds(2);

void writeStderr(const char *message) {
  if (!message)
    return;
  const std::size_t length = std::strlen(message);
  std::size_t written = 0;
  while (written < length) {
    const ssize_t chunk =
        ::write(STDERR_FILENO, message + written, length - written);
    if (chunk < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (chunk == 0)
      break;
    written += static_cast<std::size_t>(chunk);
  }
}

bool readStdinPayload(QByteArray &payload) {
  payload.clear();
  char buffer[65536];
  for (;;) {
    const ssize_t readBytes = ::read(STDIN_FILENO, buffer, sizeof(buffer));
    if (readBytes > 0) {
      if (payload.size() + readBytes > kMaxClipboardImageBytes) {
        payload.clear();
        return false;
      }
      payload.append(buffer, static_cast<qsizetype>(readBytes));
      continue;
    }
    if (readBytes == 0)
      return !payload.isEmpty();
    if (errno == EINTR)
      continue;
    payload.clear();
    return false;
  }
}

void detachStandardStreams() {
  const int devNull = ::open("/dev/null", O_RDWR);
  if (devNull < 0) {
    ::close(STDIN_FILENO);
    ::close(STDOUT_FILENO);
    ::close(STDERR_FILENO);
    return;
  }
  static_cast<void>(::dup2(devNull, STDIN_FILENO));
  static_cast<void>(::dup2(devNull, STDOUT_FILENO));
  static_cast<void>(::dup2(devNull, STDERR_FILENO));
  if (devNull > STDERR_FILENO)
    ::close(devNull);
}
} // namespace

namespace clipboard_detail {
struct DataControlState {
  wl_display *display = nullptr;
  wl_registry *registry = nullptr;
  wl_seat *seat = nullptr;
  ext_data_control_manager_v1 *manager = nullptr;
  ext_data_control_device_v1 *device = nullptr;
  ext_data_control_source_v1 *source = nullptr;
  std::vector<ext_data_control_offer_v1 *> offers;
  ClipboardTransferQueue transfers;
  bool cancelled = false;
  bool finished = false;

  explicit DataControlState(QByteArray png) : transfers(std::move(png)) {}

  ~DataControlState() {
    transfers.closeAll();
    for (ext_data_control_offer_v1 *offer : offers) {
      if (offer)
        ext_data_control_offer_v1_destroy(offer);
    }
    if (source)
      ext_data_control_source_v1_destroy(source);
    if (device)
      ext_data_control_device_v1_destroy(device);
    if (seat)
      wl_seat_destroy(seat);
    if (manager)
      ext_data_control_manager_v1_destroy(manager);
    if (registry)
      wl_registry_destroy(registry);
    if (display)
      wl_display_disconnect(display);
  }

  DataControlState(const DataControlState &) = delete;
  DataControlState &operator=(const DataControlState &) = delete;
};

void offerMimeType(void *, ext_data_control_offer_v1 *, const char *) {}

constexpr ext_data_control_offer_v1_listener kOfferListener{offerMimeType};

void destroyTrackedOffer(DataControlState &state,
                         ext_data_control_offer_v1 *offer) {
  if (!offer)
    return;
  const auto it = std::find(state.offers.begin(), state.offers.end(), offer);
  if (it != state.offers.end())
    state.offers.erase(it);
  ext_data_control_offer_v1_destroy(offer);
}

void deviceDataOffer(void *data, ext_data_control_device_v1 *,
                     ext_data_control_offer_v1 *offer) {
  if (!offer)
    return;
  auto &state = *static_cast<DataControlState *>(data);
  ext_data_control_offer_v1_add_listener(offer, &kOfferListener, nullptr);
  state.offers.push_back(offer);
}

void deviceSelection(void *data, ext_data_control_device_v1 *,
                     ext_data_control_offer_v1 *offer) {
  destroyTrackedOffer(*static_cast<DataControlState *>(data), offer);
}

void deviceFinished(void *data, ext_data_control_device_v1 *) {
  auto &state = *static_cast<DataControlState *>(data);
  state.finished = true;
  state.cancelled = true;
}

void devicePrimarySelection(void *data, ext_data_control_device_v1 *,
                            ext_data_control_offer_v1 *offer) {
  destroyTrackedOffer(*static_cast<DataControlState *>(data), offer);
}

constexpr ext_data_control_device_v1_listener kDeviceListener{
    deviceDataOffer,
    deviceSelection,
    deviceFinished,
    devicePrimarySelection,
};

void sourceSend(void *data, ext_data_control_source_v1 *, const char *mimeType,
                int32_t fd) {
  auto &state = *static_cast<DataControlState *>(data);
  state.transfers.enqueue(mimeType ? std::string(mimeType) : std::string(), fd);
}

void sourceCancelled(void *data, ext_data_control_source_v1 *) {
  static_cast<DataControlState *>(data)->cancelled = true;
}

constexpr ext_data_control_source_v1_listener kSourceListener{
    sourceSend,
    sourceCancelled,
};

void registryGlobal(void *data, wl_registry *registry, uint32_t name,
                    const char *interface, uint32_t version) {
  auto &state = *static_cast<DataControlState *>(data);
  if (!state.manager &&
      std::strcmp(interface, ext_data_control_manager_v1_interface.name) == 0) {
    state.manager = static_cast<ext_data_control_manager_v1 *>(wl_registry_bind(
        registry, name, &ext_data_control_manager_v1_interface,
        std::min(version, 1U)));
  } else if (!state.seat &&
             std::strcmp(interface, wl_seat_interface.name) == 0) {
    state.seat = static_cast<wl_seat *>(wl_registry_bind(
        registry, name, &wl_seat_interface, std::min(version, 1U)));
  }
}

void registryRemoved(void *, wl_registry *, uint32_t) {}

constexpr wl_registry_listener kRegistryListener{registryGlobal,
                                                 registryRemoved};

void offerClipboardImageMimeTypes(ext_data_control_source_v1 *source) {
  for (const char *mimeType : kClipboardImageMimeTypes)
    ext_data_control_source_v1_offer(source, mimeType);
}

void serveEventLoop(DataControlState &state) {
  std::optional<std::chrono::steady_clock::time_point> cancelledAt;
  std::vector<pollfd> pollFds;

  for (;;) {
    const auto beforeStart = std::chrono::steady_clock::now();
    state.transfers.startPending(beforeStart);
    const auto now = std::chrono::steady_clock::now();
    state.transfers.pruneStalled(now, kTransferStallTimeout);

    if (state.cancelled) {
      if (!cancelledAt.has_value())
        cancelledAt = now;
      if (!state.transfers.hasActive() ||
          now - *cancelledAt >= kCancelledDrainTimeout)
        break;
    }

    bool watchingWayland = false;
    bool needWaylandFlush = false;
    if (!state.cancelled) {
      if (wl_display_dispatch_pending(state.display) < 0)
        break;
      if (state.cancelled || state.transfers.hasPending())
        continue;

      bool dispatchFailed = false;
      while (wl_display_prepare_read(state.display) != 0) {
        if (wl_display_dispatch_pending(state.display) < 0) {
          dispatchFailed = true;
          break;
        }
        if (state.cancelled || state.transfers.hasPending())
          break;
      }
      if (dispatchFailed)
        break;
      if (state.cancelled || state.transfers.hasPending())
        continue;

      if (wl_display_flush(state.display) < 0) {
        if (errno != EAGAIN) {
          wl_display_cancel_read(state.display);
          break;
        }
        needWaylandFlush = true;
      }
      watchingWayland = true;
    }

    pollFds.clear();
    if (watchingWayland) {
      pollFds.push_back(
          {wl_display_get_fd(state.display),
           static_cast<short>(POLLIN | (needWaylandFlush ? POLLOUT : 0)), 0});
    }
    const auto &active = state.transfers.active();
    const std::size_t transferStart = pollFds.size();
    for (const auto &transfer : active)
      pollFds.push_back({transfer.fd, POLLOUT, 0});

    int timeoutMs = -1;
    if (cancelledAt.has_value()) {
      const auto elapsed =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - *cancelledAt);
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              kCancelledDrainTimeout) -
          elapsed;
      timeoutMs = static_cast<int>(std::max<std::chrono::milliseconds::rep>(
          1, std::min<std::chrono::milliseconds::rep>(remaining.count(),
                                                      1000)));
    } else if (!active.empty()) {
      timeoutMs = 1000;
    }

    const int ready =
        ::poll(pollFds.data(), static_cast<nfds_t>(pollFds.size()), timeoutMs);
    if (ready < 0) {
      if (watchingWayland)
        wl_display_cancel_read(state.display);
      if (errno == EINTR)
        continue;
      break;
    }

    bool waylandFailed = false;
    if (watchingWayland) {
      const short revents = pollFds[0].revents;
      if (revents & POLLIN) {
        if (wl_display_read_events(state.display) < 0)
          waylandFailed = true;
      } else if (revents & (POLLERR | POLLHUP | POLLNVAL)) {
        wl_display_cancel_read(state.display);
        waylandFailed = true;
      } else {
        wl_display_cancel_read(state.display);
      }
      if (!waylandFailed && (revents & POLLOUT)) {
        if (wl_display_flush(state.display) < 0 && errno != EAGAIN)
          waylandFailed = true;
      }
    }

    const auto afterPoll = std::chrono::steady_clock::now();
    for (std::size_t i = transferStart; i < pollFds.size(); ++i) {
      if (pollFds[i].revents != 0)
        state.transfers.advance(pollFds[i].fd, pollFds[i].revents, afterPoll);
    }

    if (waylandFailed)
      break;
  }
}
} // namespace clipboard_detail

QByteArray encodePngAsBmp(const QByteArray &png) {
  if (png.isEmpty())
    return {};
  // Lift Qt's 256 MiB decode ceiling so tall stitched captures can still be
  // converted to BMP when a receiver requests image/bmp.
  QImageReader::setAllocationLimit(0);
  QBuffer input;
  input.setData(png);
  if (!input.open(QIODevice::ReadOnly))
    return {};
  QImageReader reader(&input, "PNG");
  const QImage image = reader.read();
  if (image.isNull())
    return {};

  QImage toSave = image;
  if (image.hasAlphaChannel()) {
    QImage flat(image.size(), QImage::Format_RGB32);
    flat.fill(Qt::white);
    QPainter painter(&flat);
    painter.drawImage(0, 0, image);
    toSave = flat;
  }

  QByteArray bmp;
  QBuffer output(&bmp);
  if (!output.open(QIODevice::WriteOnly) || !toSave.save(&output, "BMP"))
    return {};
  return bmp;
}

ClipboardTransferQueue::ClipboardTransferQueue(QByteArray png)
    : png_(std::move(png)) {}

ClipboardTransferQueue::~ClipboardTransferQueue() { closeAll(); }

void ClipboardTransferQueue::enqueue(std::string mimeType, int fd) {
  if (fd < 0)
    return;
  if (pending_.size() + active_.size() >= kMaxConcurrentTransfers) {
    ::close(fd);
    return;
  }
  pending_.push_back({std::move(mimeType), fd});
}

const QByteArray *
ClipboardTransferQueue::payloadForMime(const std::string &mimeType) {
  if (mimeType == kClipboardImageMimeTypes[0])
    return png_.isEmpty() ? nullptr : &png_;
  if (mimeType == kClipboardImageMimeTypes[1]) {
    if (!bmpEncoded_) {
      bmpEncoded_ = true;
      ++bmpEncodeCount_;
      bmp_ = encodePngAsBmp(png_);
    }
    return bmp_.isEmpty() ? nullptr : &bmp_;
  }
  return nullptr;
}

ClipboardTransferQueue::WriteStatus
ClipboardTransferQueue::writeChunk(ActiveTransfer &transfer,
                                   std::chrono::steady_clock::time_point now) {
  while (transfer.offset < transfer.payload->size()) {
    const char *data = transfer.payload->constData() + transfer.offset;
    const auto remaining =
        static_cast<std::size_t>(transfer.payload->size() - transfer.offset);
    const ssize_t written = ::write(transfer.fd, data, remaining);
    if (written > 0) {
      transfer.offset += static_cast<qsizetype>(written);
      transfer.lastProgress = now;
      continue;
    }
    if (written < 0) {
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return WriteStatus::WouldBlock;
      return WriteStatus::Failed;
    }
    return WriteStatus::Failed;
  }
  return WriteStatus::Done;
}

void ClipboardTransferQueue::startPending(
    std::chrono::steady_clock::time_point now) {
  if (pending_.empty())
    return;
  std::vector<PendingRequest> requests = std::move(pending_);
  pending_.clear();

  for (PendingRequest &request : requests) {
    const int flags = ::fcntl(request.fd, F_GETFL, 0);
    if (flags >= 0)
      static_cast<void>(::fcntl(request.fd, F_SETFL, flags | O_NONBLOCK));

    const bool encodedBefore = bmpEncoded_;
    const QByteArray *payload = payloadForMime(request.mimeType);
    const auto transferNow =
        (!encodedBefore && bmpEncoded_)
            ? std::max(now, std::chrono::steady_clock::now())
            : now;
    if (!encodedBefore && bmpEncoded_ && transferNow > now) {
      const auto encodeElapsed = transferNow - now;
      for (ActiveTransfer &active : active_)
        active.lastProgress += encodeElapsed;
    }
    if (!payload) {
      ::close(request.fd);
      continue;
    }
    ActiveTransfer transfer{request.fd, payload, 0, transferNow};
    if (writeChunk(transfer, transferNow) == WriteStatus::WouldBlock)
      active_.push_back(transfer);
    else
      ::close(transfer.fd);
  }
}

void ClipboardTransferQueue::advance(
    int fd, short revents, std::chrono::steady_clock::time_point now) {
  const auto it = std::find_if(
      active_.begin(), active_.end(),
      [fd](const ActiveTransfer &transfer) { return transfer.fd == fd; });
  if (it == active_.end())
    return;

  if ((revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 &&
      (revents & POLLOUT) == 0) {
    ::close(it->fd);
    active_.erase(it);
    return;
  }
  if ((revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
    if (writeChunk(*it, now) != WriteStatus::WouldBlock) {
      ::close(it->fd);
      active_.erase(it);
    }
  }
}

void ClipboardTransferQueue::pruneStalled(
    std::chrono::steady_clock::time_point now,
    std::chrono::milliseconds stallTimeout) {
  const auto removeFrom = std::remove_if(
      active_.begin(), active_.end(), [&](const ActiveTransfer &transfer) {
        if (now - transfer.lastProgress < stallTimeout)
          return false;
        ::close(transfer.fd);
        return true;
      });
  active_.erase(removeFrom, active_.end());
}

void ClipboardTransferQueue::closeAll() {
  for (const PendingRequest &request : pending_) {
    if (request.fd >= 0)
      ::close(request.fd);
  }
  pending_.clear();
  for (const ActiveTransfer &transfer : active_) {
    if (transfer.fd >= 0)
      ::close(transfer.fd);
  }
  active_.clear();
}

int runWaylandClipboardServer() {
  std::signal(SIGPIPE, SIG_IGN);

  QByteArray png;
  if (!readStdinPayload(png)) {
    writeStderr("Could not read clipboard image from standard input\n");
    return 1;
  }

  clipboard_detail::DataControlState state(std::move(png));
  state.display = wl_display_connect(nullptr);
  if (!state.display) {
    writeStderr("Could not connect to Wayland display\n");
    return kClipboardProtocolUnavailableExitCode;
  }

  state.registry = wl_display_get_registry(state.display);
  if (!state.registry) {
    writeStderr("Could not open Wayland registry\n");
    return 1;
  }
  wl_registry_add_listener(state.registry, &clipboard_detail::kRegistryListener,
                           &state);
  if (wl_display_roundtrip(state.display) < 0) {
    writeStderr("Wayland registry roundtrip failed\n");
    return 1;
  }
  if (!state.manager || !state.seat) {
    writeStderr("Compositor does not expose ext-data-control-v1\n");
    return kClipboardProtocolUnavailableExitCode;
  }

  state.device =
      ext_data_control_manager_v1_get_data_device(state.manager, state.seat);
  state.source = ext_data_control_manager_v1_create_data_source(state.manager);
  if (!state.device || !state.source) {
    writeStderr("Could not create Wayland clipboard selection\n");
    return 1;
  }
  ext_data_control_device_v1_add_listener(
      state.device, &clipboard_detail::kDeviceListener, &state);
  ext_data_control_source_v1_add_listener(
      state.source, &clipboard_detail::kSourceListener, &state);
  clipboard_detail::offerClipboardImageMimeTypes(state.source);
  ext_data_control_device_v1_set_selection(state.device, state.source);
  if (wl_display_roundtrip(state.display) < 0 || state.finished) {
    writeStderr("Could not set Wayland clipboard selection\n");
    return 1;
  }

  if (state.cancelled && !state.transfers.hasPending())
    return 0;

  std::fflush(nullptr);
  const pid_t pid = ::fork();
  if (pid < 0) {
    writeStderr("Could not daemonize clipboard server\n");
    return 1;
  }
  if (pid > 0)
    ::_exit(0);

  static_cast<void>(::setsid());
  detachStandardStreams();
  clipboard_detail::serveEventLoop(state);
  return 0;
}
