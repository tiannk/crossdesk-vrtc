#include "rtc_media.h"

#if defined(_WIN32) || defined(__linux__)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "libyuv/convert.h"
#include "nlohmann/json.hpp"

#include "bytertc_engine_ex.h"
#include "bytertc_room.h"
#include "bytertc_room_event_handler.h"
#include "bytertc_room_ex.h"
#include "rtc/bytertc_audio_frame.h"

#include "httplib.h"
#include "nv12_scaler.h"
#include "rd_log.h"
#include "rtc_config.h"

using namespace bytertc;

namespace crossdesk {
namespace rtc {
namespace {

constexpr int kMaxDisplays = 6;
constexpr int kDefaultVolume = 100;

int64_t NowMicros() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Largest even size that fits `width` x `height` inside the 4K publishing
// ceiling, preserving the aspect ratio. Returns false when no scaling is
// needed.
bool FitToPublishLimit(int width, int height, int* out_width, int* out_height) {
  if (width <= CROSSDESK_RTC_MAX_WIDTH && height <= CROSSDESK_RTC_MAX_HEIGHT) {
    return false;
  }
  const double scale = std::min(
      static_cast<double>(CROSSDESK_RTC_MAX_WIDTH) / width,
      static_cast<double>(CROSSDESK_RTC_MAX_HEIGHT) / height);
  int scaled_width = static_cast<int>(width * scale) & ~1;
  int scaled_height = static_cast<int>(height * scale) & ~1;
  if (scaled_width < 2) scaled_width = 2;
  if (scaled_height < 2) scaled_height = 2;
  *out_width = scaled_width;
  *out_height = scaled_height;
  return true;
}

// Bitrate ceiling for a published resolution, in kbps.
int BitrateForSize(int width, int height) {
  const int long_edge = std::max(width, height);
  if (long_edge >= 3840) return CROSSDESK_RTC_BITRATE_4K_KBPS;
  if (long_edge >= 2560) return CROSSDESK_RTC_BITRATE_1440P_KBPS;
  if (long_edge >= 1920) return CROSSDESK_RTC_BITRATE_1080P_KBPS;
  if (long_edge >= 1280) return CROSSDESK_RTC_BITRATE_720P_KBPS;
  return CROSSDESK_RTC_BITRATE_SD_KBPS;
}

struct TokenInfo {
  std::string app_id;
  std::string room_id;
  std::string uid;
  std::string token;
  bool ok() const {
    return !app_id.empty() && !room_id.empty() && !uid.empty() && !token.empty();
  }
};

TokenInfo FetchToken(const std::string& room, const std::string& role,
                     const std::string& uid) {
  TokenInfo out;
  try {
    httplib::Client client(CROSSDESK_RTC_TOKEN_HOST, CROSSDESK_RTC_TOKEN_PORT);
    client.set_connection_timeout(3, 0);
    client.set_read_timeout(5, 0);
    const std::string path = std::string(CROSSDESK_RTC_TOKEN_PATH) + "?room=" +
                             room + "&role=" + role + "&uid=" + uid;
    auto response = client.Get(path.c_str());
    if (!response || response->status != 200) {
      LOG_WARN("RTC token request failed: status={}",
               response ? response->status : -1);
      return out;
    }
    auto json = nlohmann::json::parse(response->body, nullptr, false);
    if (json.is_discarded() || !json.is_object()) {
      LOG_WARN("RTC token response is not valid JSON");
      return out;
    }
    out.app_id = json.value("app_id", "");
    out.room_id = json.value("room_id", room);
    out.uid = json.value("uid", uid);
    out.token = json.value("token", "");
  } catch (const std::exception& e) {
    LOG_WARN("RTC token request exception: {}", e.what());
  }
  return out;
}

class EngineEvents : public IRTCEngineEventHandler {};

// Room callbacks for both directions. The host only logs; viewers use the
// publish notifications to attach sinks and subscribe.
class RoomEvents : public IRTCRoomEventHandler {
 public:
  // Multi-stream subscriptions address (user_id, StreamIndex, type), so the
  // callbacks forward the publisher's user id and stream index as well.
  std::function<void(const std::string& stream_id, const std::string& user_id,
                     int stream_index)>
      on_video_publish;
  std::function<void(const std::string& stream_id, const std::string& user_id)>
      on_audio_publish;

  void onUserPublishStreamVideo(const char* stream_id,
                                const StreamInfo& stream_info,
                                bool is_publish) override {
    if (!stream_id || !is_publish || !on_video_publish) return;
    const std::string user_id =
        stream_info.user_id ? stream_info.user_id : "";
    on_video_publish(stream_id, user_id, stream_info.stream_index);
  }
  void onUserPublishStreamAudio(const char* stream_id,
                                const StreamInfo& stream_info,
                                bool is_publish) override {
    if (!stream_id || !is_publish || !on_audio_publish) return;
    const std::string user_id =
        stream_info.user_id ? stream_info.user_id : "";
    on_audio_publish(stream_id, user_id);
  }
};

// Converts the SDK's decoded I420 output into the packed NV12 frames that
// CrossDesk rendering already consumes.
class I420ToNv12Sink : public IVideoSink {
 public:
  using Callback =
      std::function<void(const uint8_t*, size_t, int, int, int64_t)>;

  I420ToNv12Sink(std::string remote_id, int display_index, Callback callback)
      : remote_id_(std::move(remote_id)),
        display_index_(display_index),
        callback_(std::move(callback)) {}

  bool onFrame(IVideoFrame* frame) override {
    if (!frame || frame->pixelFormat() != kVideoPixelFormatI420) return true;
    const int width = frame->width();
    const int height = frame->height();
    if (width <= 0 || height <= 0 || (width & 1) || (height & 1) ||
        frame->numberOfPlanes() < 3) {
      return true;
    }
    const size_t size = static_cast<size_t>(width) * height * 3 / 2;
    if (buffer_.size() != size) buffer_.resize(size);
    const int status = libyuv::I420ToNV12(
        frame->planeData(0), frame->planeStride(0), frame->planeData(1),
        frame->planeStride(1), frame->planeData(2), frame->planeStride(2),
        buffer_.data(), width,
        buffer_.data() + static_cast<size_t>(width) * height, width, width,
        height);
    if (status == 0 && callback_) {
      callback_(buffer_.data(), size, width, height, NowMicros());
    }
    return true;
  }
  int getRenderElapse() override { return 0; }

  const std::string& remote_id() const { return remote_id_; }
  int display_index() const { return display_index_; }

 private:
  std::string remote_id_;
  int display_index_ = 0;
  Callback callback_;
  std::vector<uint8_t> buffer_;
};

}  // namespace

struct RtcMedia::Impl {
  // One engine per Volcengine AppID. A process-wide singleton engine would
  // force every room onto the same AppID, which defeats spreading rooms over
  // the three configured apps.
  struct EngineSlot {
    IRTCEngineEx* engine = nullptr;
    std::unique_ptr<EngineEvents> events;
    bool audio_source_ready = false;
  };

  std::recursive_mutex mutex;
  std::map<std::string, EngineSlot> engines;

  struct Viewer {
    IRTCEngineEx* engine = nullptr;
    IRTCRoom* room = nullptr;
    std::unique_ptr<RoomEvents> events;
    std::map<std::string, std::unique_ptr<I420ToNv12Sink>> sinks;
    std::string audio_stream;
    int volume = kDefaultVolume;
    std::string remote_id;
  };
  std::map<std::string, std::unique_ptr<Viewer>> viewers;

  IRTCEngineEx* host_engine = nullptr;
  IRTCRoom* host_room = nullptr;
  std::unique_ptr<RoomEvents> host_events;
  std::string host_room_id;
  bool host_joined = false;
  bool video_source_ready[kMaxDisplays] = {};
  bool video_published[kMaxDisplays] = {};
  int encoder_width[kMaxDisplays] = {};
  int encoder_height[kMaxDisplays] = {};
  int encoder_bitrate[kMaxDisplays] = {};
  std::vector<uint8_t> i420_buffer;
  std::vector<uint8_t> scale_scratch;
  std::vector<uint8_t> scaled_nv12;
  std::mutex push_mutex;

  std::mutex callback_mutex;
  VideoFrameCallback frame_callback;

  IRTCEngineEx* EnsureEngine(const std::string& app_id) {
    if (app_id.empty()) return nullptr;
    auto found = engines.find(app_id);
    if (found != engines.end()) return found->second.engine;

    EngineSlot slot;
    slot.events = std::make_unique<EngineEvents>();
    EngineConfig config{};
    config.app_id = app_id.c_str();
    // Headless hosts have no sound card; allow disabling device access so the
    // engine can still be created there.
    const char* no_audio = std::getenv("CROSSDESK_RTC_NO_AUDIO_DEVICE");
    if (no_audio && std::string(no_audio) == "1") {
      config.parameters = "{\"no_audio_device\":1}";
    }
    // This process streams a live desktop/game feed that the controller drives
    // with a captured mouse, so ask the SDK for its game-scene media path
    // (lower latency than the default communication profile). Set
    // CROSSDESK_RTC_GAME_SCENE=0 to fall back for troubleshooting.
    const char* game_scene = std::getenv("CROSSDESK_RTC_GAME_SCENE");
    config.is_game_scene = !(game_scene && std::string(game_scene) == "0");
    slot.engine = IRTCEngineEx::createRTCEngineExMulti(config, slot.events.get());
    if (!slot.engine) {
      LOG_ERROR("Failed to create Volcengine RTC engine (app_id={})", app_id);
      return nullptr;
    }
    slot.engine->setAudioScenario(kAudioScenarioTypeChatRoom);
    LOG_INFO("RTC engine ready (app_id={}, game_scene={})", app_id,
             config.is_game_scene ? "on" : "off");
    IRTCEngineEx* engine = slot.engine;
    engines.emplace(app_id, std::move(slot));
    return engine;
  }

  void EnsureAudioSource(EngineSlot& slot) {
    if (!slot.engine || slot.audio_source_ready) return;
    if (slot.engine->setAudioSourceType(kAudioSourceTypeExternal) == 0) {
      slot.audio_source_ready = true;
      LOG_INFO("RTC external audio source enabled");
    } else {
      LOG_WARN("RTC setAudioSourceType failed");
    }
  }

  void DestroyRoom(IRTCRoom** room, std::unique_ptr<RoomEvents>* events) {
    if (*room) {
      (*room)->leaveRoom();
      (*room)->setRTCRoomEventHandler(nullptr);
      (*room)->destroy();
      *room = nullptr;
    }
    events->reset();
  }

  void PushVideoFrame(int display_index, const uint8_t* nv12, size_t size,
                      int width, int height, int64_t timestamp_us) {
    if (!host_engine || !host_room || !host_joined) return;
    if (display_index < 0 || display_index >= kMaxDisplays) return;
    if (!nv12 || width <= 0 || height <= 0 || (width & 1) || (height & 1)) return;
    const size_t expected = static_cast<size_t>(width) * height * 3 / 2;
    if (size < expected) return;

    const auto stream_index = static_cast<StreamIndex>(display_index);
    std::lock_guard<std::mutex> lock(push_mutex);

    if (!video_source_ready[display_index]) {
      VideoSourceConfig source{};
      source.source_type = kVideoSourceTypeExternal;
      source.content_category = kVideoContentCategoryScreen;
      if (host_engine->setVideoSource(stream_index, source) != 0) {
        LOG_WARN("RTC setVideoSource failed for display {}", display_index);
        return;
      }
      video_source_ready[display_index] = true;
      LOG_INFO("RTC external video source enabled for display {}",
               display_index);
    }

    // Multi-stream publishing: each display is its own StreamIndex and must be
    // published explicitly because the room was joined with auto-publish off.
    if (!video_published[display_index]) {
      auto* room_ex = static_cast<IRTCRoomEx*>(host_room);
      if (room_ex &&
          room_ex->publishStream(stream_index, kMediaStreamTypeVideo) == 0) {
        video_published[display_index] = true;
        LOG_INFO("RTC publishing display {} video", display_index);
      }
    }

    // Scale anything larger than 4K down to the publishing ceiling; the
    // aspect ratio is preserved so the remote layout is unchanged.
    int publish_width = width;
    int publish_height = height;
    const uint8_t* publish_nv12 = nv12;
    if (FitToPublishLimit(width, height, &publish_width, &publish_height)) {
      const size_t scaled_size =
          static_cast<size_t>(publish_width) * publish_height * 3 / 2;
      if (scaled_nv12.size() != scaled_size) scaled_nv12.resize(scaled_size);
      const size_t y_size = static_cast<size_t>(width) * height;
      if (ScaleNv12ViaI420(nv12, width, nv12 + y_size, width, width, height,
                           scaled_nv12.data(), publish_width,
                           scaled_nv12.data() +
                               static_cast<size_t>(publish_width) * publish_height,
                           publish_width, publish_width, publish_height,
                           libyuv::kFilterBox, &scale_scratch) != 0) {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 5) {
          LOG_WARN("RTC failed to scale {}x{} to {}x{}", width, height,
                   publish_width, publish_height);
        }
        return;
      }
      publish_nv12 = scaled_nv12.data();
    }

    const int bitrate = BitrateForSize(publish_width, publish_height);
    if (encoder_width[display_index] != publish_width ||
        encoder_height[display_index] != publish_height ||
        encoder_bitrate[display_index] != bitrate) {
      VideoEncoderConfig config{};
      config.width = publish_width;
      config.height = publish_height;
      config.frame_rate = CROSSDESK_RTC_MAX_FPS;
      config.max_bitrate = bitrate;
      config.key_frame_interval_ms = CROSSDESK_RTC_KEYFRAME_INTERVAL_MS;
      config.encoder_preference = kVideoEncodePreferenceFramerate;
      if (host_engine->setVideoEncoderConfig(stream_index, &config, 1) == 0) {
        encoder_width[display_index] = publish_width;
        encoder_height[display_index] = publish_height;
        encoder_bitrate[display_index] = bitrate;
        LOG_INFO("RTC encoder {}x{}@{}fps {}kbps (display {})", publish_width,
                 publish_height, CROSSDESK_RTC_MAX_FPS, bitrate, display_index);
      }
    }

    const size_t y_size = static_cast<size_t>(publish_width) * publish_height;
    const size_t chroma_size = y_size / 4;
    const size_t i420_size = y_size + chroma_size * 2;
    if (i420_buffer.size() != i420_size) i420_buffer.resize(i420_size);
    libyuv::NV12ToI420(
        publish_nv12, publish_width,
        publish_nv12 + static_cast<size_t>(publish_width) * publish_height,
        publish_width, i420_buffer.data(), publish_width,
        i420_buffer.data() + y_size, publish_width / 2,
        i420_buffer.data() + y_size + chroma_size, publish_width / 2,
        publish_width, publish_height);

    VideoFrameData frame{};
    frame.buffer_type = kVideoBufferTypeRawMemory;
    frame.pixel_format = kVideoPixelFormatI420;
    frame.number_of_planes = 3;
    frame.plane_data[0] = i420_buffer.data();
    frame.plane_data[1] = i420_buffer.data() + y_size;
    frame.plane_data[2] = i420_buffer.data() + y_size + chroma_size;
    frame.plane_stride[0] = publish_width;
    frame.plane_stride[1] = publish_width / 2;
    frame.plane_stride[2] = publish_width / 2;
    frame.width = publish_width;
    frame.height = publish_height;
    frame.timestamp_us = timestamp_us > 0 ? timestamp_us : NowMicros();
    const int status = host_engine->pushExternalVideoFrame(stream_index, frame);
    if (status != 0) {
      static std::atomic<int> logged{0};
      if (logged.fetch_add(1) < 5) {
        LOG_WARN("RTC pushExternalVideoFrame failed: {}", status);
      }
    }
  }

  void PushAudioFrame(const uint8_t* pcm, size_t size, int64_t timestamp_us) {
    if (!host_engine || !host_room || !host_joined) return;
    if (!pcm || size == 0) return;
    auto slot = engines.find(host_app_id);
    if (slot == engines.end() || !slot->second.audio_source_ready) return;

    AudioFrameBuilder builder{};
    builder.sample_rate = kAudioSampleRate48000;
    builder.channel = kAudioChannelMono;
    builder.timestamp_us = timestamp_us > 0 ? timestamp_us : NowMicros();
    builder.data = const_cast<uint8_t*>(pcm);
    builder.data_size = static_cast<int64_t>(size);
    builder.deep_copy = true;
    IAudioFrame* frame = buildAudioFrame(builder);
    if (!frame) return;
    host_engine->pushExternalAudioFrame(frame);
    frame->release();
  }

  std::string host_app_id;

  void DispatchFrame(const std::string& remote_id, int display_index,
                     const uint8_t* nv12, size_t size, int width, int height,
                     int64_t timestamp_us) {
    VideoFrameCallback callback;
    {
      std::lock_guard<std::mutex> lock(callback_mutex);
      callback = frame_callback;
    }
    if (!callback) return;
    callback(remote_id, display_index, nv12, size, width, height, timestamp_us);
  }

  void AttachViewerStream(Viewer* viewer, const std::string& stream_id,
                          const std::string& user_id, int display_index) {
    if (!viewer || !viewer->engine || !viewer->room || user_id.empty()) return;
    if (display_index < 0 || display_index >= kMaxDisplays) return;
    if (viewer->sinks.find(stream_id) != viewer->sinks.end()) return;

    auto sink = std::make_unique<I420ToNv12Sink>(
        viewer->remote_id, display_index,
        [this, remote_id = viewer->remote_id, display_index](
            const uint8_t* nv12, size_t size, int width, int height,
            int64_t timestamp_us) {
          DispatchFrame(remote_id, display_index, nv12, size, width, height,
                        timestamp_us);
        });
    RemoteVideoSinkConfig config{};
    config.pixel_format = kVideoPixelFormatI420;
    if (viewer->engine->setRemoteVideoSink(stream_id.c_str(), sink.get(),
                                           config) != 0) {
      LOG_WARN("RTC setRemoteVideoSink failed for stream {}", stream_id);
      return;
    }
    auto* room_ex = static_cast<IRTCRoomEx*>(viewer->room);
    const auto stream_index = static_cast<StreamIndex>(display_index);
    if (room_ex) {
      room_ex->subscribeStream(user_id.c_str(), stream_index,
                               kMediaStreamTypeVideo);
    }
    LOG_INFO("RTC viewer {} attached stream {} (display {}) user {}",
             viewer->remote_id, stream_id, display_index, user_id);
    viewer->sinks.emplace(stream_id, std::move(sink));
  }

  void AttachViewerAudio(Viewer* viewer, const std::string& stream_id,
                         const std::string& user_id) {
    if (!viewer || !viewer->room || user_id.empty()) return;
    viewer->audio_stream = stream_id;
    auto* room_ex = static_cast<IRTCRoomEx*>(viewer->room);
    if (room_ex) {
      // Desktop audio is published on the main stream.
      room_ex->subscribeStream(user_id.c_str(), kStreamIndexMain,
                               kMediaStreamTypeAudio);
    }
    if (viewer->engine) {
      viewer->engine->setRemoteAudioPlaybackVolume(stream_id.c_str(),
                                                   viewer->volume);
    }
    LOG_INFO("RTC viewer {} subscribed audio {} user {}", viewer->remote_id,
             stream_id, user_id);
  }

  void DetachViewer(Viewer* viewer) {
    if (!viewer) return;
    if (viewer->engine) {
      for (const auto& entry : viewer->sinks) {
        RemoteVideoSinkConfig config{};
        config.pixel_format = kVideoPixelFormatI420;
        viewer->engine->setRemoteVideoSink(entry.first.c_str(), nullptr, config);
      }
    }
    viewer->sinks.clear();
    DestroyRoom(&viewer->room, &viewer->events);
  }
};

RtcMedia& RtcMedia::Instance() {
  static RtcMedia instance;
  return instance;
}

RtcMedia::RtcMedia() : impl_(std::make_unique<Impl>()) {}
RtcMedia::~RtcMedia() { Shutdown(); }

bool RtcMedia::JoinHostRoom(const std::string& device_id, std::string* error) {
  if (device_id.empty()) {
    if (error) *error = "empty device id";
    return false;
  }
  auto& impl = *impl_;
  std::lock_guard<std::recursive_mutex> lock(impl.mutex);
  if (impl.host_joined && impl.host_room_id == device_id) return true;

  if (impl.host_room) {
    impl.DestroyRoom(&impl.host_room, &impl.host_events);
    impl.host_joined = false;
    impl.host_room_id.clear();
  }

  const std::string room_id = "cd-" + device_id;
  TokenInfo token = FetchToken(room_id, "publish", "host-" + device_id);
  if (!token.ok()) {
    if (error) *error = "token unavailable";
    LOG_WARN("RTC host token unavailable for room {}", room_id);
    return false;
  }
  IRTCEngineEx* engine = impl.EnsureEngine(token.app_id);
  if (!engine) {
    if (error) *error = "engine create failed";
    return false;
  }
  impl.EnsureAudioSource(impl.engines[token.app_id]);

  impl.host_events = std::make_unique<RoomEvents>();
  impl.host_room = engine->createRTCRoom(token.room_id.c_str());
  if (!impl.host_room) {
    impl.host_events.reset();
    if (error) *error = "room create failed";
    LOG_WARN("RTC host room create failed for {}", token.room_id);
    return false;
  }
  impl.host_room->setRTCRoomEventHandler(impl.host_events.get());

  UserInfo user{};
  user.uid = token.uid.c_str();
  RTCRoomConfig config{};
  config.is_auto_publish_audio = false;
  config.is_auto_publish_video = false;
  config.is_auto_subscribe_audio = false;
  config.is_auto_subscribe_video = false;
  const int join =
      impl.host_room->joinRoom(token.token.c_str(), user, true, config);
  if (join != 0) {
    LOG_WARN("RTC host joinRoom failed: {}", join);
    impl.DestroyRoom(&impl.host_room, &impl.host_events);
    if (error) *error = "join failed";
    return false;
  }

  impl.host_engine = engine;
  impl.host_app_id = token.app_id;
  // Video streams are published one display at a time as frames arrive; only
  // the main-stream desktop audio is published up front.
  impl.host_room->publishStreamAudio(true);
  impl.host_joined = true;
  impl.host_room_id = device_id;
  LOG_INFO("RTC host room joined: room={} uid={}", token.room_id, token.uid);
  return true;
}

void RtcMedia::LeaveHostRoom() {
  auto& impl = *impl_;
  std::lock_guard<std::recursive_mutex> lock(impl.mutex);
  if (!impl.host_room) {
    impl.host_joined = false;
    impl.host_room_id.clear();
    return;
  }
  impl.host_room->publishStreamAudio(false);
  impl.DestroyRoom(&impl.host_room, &impl.host_events);
  impl.host_engine = nullptr;
  impl.host_app_id.clear();
  impl.host_joined = false;
  impl.host_room_id.clear();
  std::memset(impl.video_source_ready, 0, sizeof(impl.video_source_ready));
  std::memset(impl.video_published, 0, sizeof(impl.video_published));
  std::memset(impl.encoder_width, 0, sizeof(impl.encoder_width));
  std::memset(impl.encoder_height, 0, sizeof(impl.encoder_height));
  std::memset(impl.encoder_bitrate, 0, sizeof(impl.encoder_bitrate));
  LOG_INFO("RTC host room left");
}

bool RtcMedia::HostJoined() {
  auto& impl = *impl_;
  std::lock_guard<std::recursive_mutex> lock(impl.mutex);
  return impl.host_joined;
}

void RtcMedia::PushVideo(int display_index, const uint8_t* nv12, size_t size,
                         int width, int height, int64_t timestamp_us) {
  impl_->PushVideoFrame(display_index, nv12, size, width, height, timestamp_us);
}

void RtcMedia::PushAudio(const uint8_t* pcm, size_t size, int64_t timestamp_us) {
  impl_->PushAudioFrame(pcm, size, timestamp_us);
}

bool RtcMedia::JoinViewerRoom(const std::string& remote_id,
                              const std::string& viewer_uid,
                              std::string* error) {
  if (remote_id.empty()) {
    if (error) *error = "empty remote id";
    return false;
  }
  auto& impl = *impl_;
  std::lock_guard<std::recursive_mutex> lock(impl.mutex);
  if (impl.viewers.find(remote_id) != impl.viewers.end()) return true;

  const std::string room_id = "cd-" + remote_id;
  TokenInfo token = FetchToken(room_id, "subscribe", viewer_uid);
  if (!token.ok()) {
    if (error) *error = "token unavailable";
    LOG_WARN("RTC viewer token unavailable for room {}", room_id);
    return false;
  }
  IRTCEngineEx* engine = impl.EnsureEngine(token.app_id);
  if (!engine) {
    if (error) *error = "engine create failed";
    return false;
  }

  auto viewer = std::make_unique<Impl::Viewer>();
  viewer->engine = engine;
  viewer->remote_id = remote_id;
  viewer->events = std::make_unique<RoomEvents>();
  viewer->events->on_video_publish = [&impl, raw = viewer.get()](
                                        const std::string& stream_id,
                                        const std::string& user_id,
                                        int stream_index) {
    std::lock_guard<std::recursive_mutex> inner(impl.mutex);
    impl.AttachViewerStream(raw, stream_id, user_id, stream_index);
  };
  viewer->events->on_audio_publish = [&impl, raw = viewer.get()](
                                        const std::string& stream_id,
                                        const std::string& user_id) {
    std::lock_guard<std::recursive_mutex> inner(impl.mutex);
    impl.AttachViewerAudio(raw, stream_id, user_id);
  };

  viewer->room = engine->createRTCRoom(token.room_id.c_str());
  if (!viewer->room) {
    if (error) *error = "room create failed";
    LOG_WARN("RTC viewer room create failed for {}", token.room_id);
    return false;
  }
  viewer->room->setRTCRoomEventHandler(viewer->events.get());

  UserInfo user{};
  user.uid = token.uid.c_str();
  RTCRoomConfig config{};
  config.is_auto_publish_audio = false;
  config.is_auto_publish_video = false;
  config.is_auto_subscribe_audio = false;
  config.is_auto_subscribe_video = false;
  const int join =
      viewer->room->joinRoom(token.token.c_str(), user, false, config);
  if (join != 0) {
    LOG_WARN("RTC viewer joinRoom failed: {}", join);
    impl.DetachViewer(viewer.get());
    if (error) *error = "join failed";
    return false;
  }

  impl.viewers.emplace(remote_id, std::move(viewer));
  LOG_INFO("RTC viewer room joined: room={} uid={}", token.room_id, token.uid);
  return true;
}

void RtcMedia::LeaveViewerRoom(const std::string& remote_id) {
  auto& impl = *impl_;
  std::lock_guard<std::recursive_mutex> lock(impl.mutex);
  auto found = impl.viewers.find(remote_id);
  if (found == impl.viewers.end()) return;
  impl.DetachViewer(found->second.get());
  impl.viewers.erase(found);
  LOG_INFO("RTC viewer room left: {}", remote_id);
}

void RtcMedia::SetViewerVolume(const std::string& remote_id, int volume) {
  auto& impl = *impl_;
  std::lock_guard<std::recursive_mutex> lock(impl.mutex);
  auto found = impl.viewers.find(remote_id);
  if (found == impl.viewers.end() || !found->second) return;
  auto& viewer = *found->second;
  viewer.volume = std::clamp(volume, 0, 400);
  if (viewer.engine && !viewer.audio_stream.empty()) {
    viewer.engine->setRemoteAudioPlaybackVolume(viewer.audio_stream.c_str(),
                                               viewer.volume);
  }
}

void RtcMedia::SetVideoFrameCallback(VideoFrameCallback callback) {
  auto& impl = *impl_;
  std::lock_guard<std::mutex> lock(impl.callback_mutex);
  impl.frame_callback = std::move(callback);
}

void RtcMedia::Shutdown() {
  if (!impl_) return;
  auto& impl = *impl_;
  std::lock_guard<std::recursive_mutex> lock(impl.mutex);

  for (auto& entry : impl.viewers) {
    impl.DetachViewer(entry.second.get());
  }
  impl.viewers.clear();

  if (impl.host_room) {
    impl.host_room->publishStreamAudio(false);
    impl.DestroyRoom(&impl.host_room, &impl.host_events);
  }
  impl.host_engine = nullptr;
  impl.host_joined = false;
  impl.host_room_id.clear();
  impl.host_app_id.clear();

  for (auto& entry : impl.engines) {
    if (entry.second.engine) {
      IRTCEngine::destroyRTCEngineMulti(entry.second.engine);
      entry.second.engine = nullptr;
    }
    entry.second.events.reset();
  }
  impl.engines.clear();
}

}  // namespace rtc
}  // namespace crossdesk

#endif  // _WIN32 || __linux__
