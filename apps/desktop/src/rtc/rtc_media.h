#ifndef _CROSSDESK_RTC_MEDIA_H_
#define _CROSSDESK_RTC_MEDIA_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace crossdesk {
namespace rtc {

// Receives decoded remote screen frames as packed NV12. `display_index` is the
// remote stream index (0 = first display, 1 = second, ...).
using VideoFrameCallback =
    std::function<void(const std::string& remote_id, int display_index,
                       const uint8_t* nv12, size_t size, int width, int height,
                       int64_t timestamp_us)>;

// Volcengine RTC media transport. CrossDesk keeps MiniRTC for signaling,
// input, clipboard and file transfer; screen video and desktop audio travel
// through this module instead.
class RtcMedia {
 public:
  static RtcMedia& Instance();
  ~RtcMedia();

  // Host side: join <device_id>'s room as publisher (video + desktop audio).
  bool JoinHostRoom(const std::string& device_id, std::string* error);
  void LeaveHostRoom();
  bool HostJoined();
  // `display_index` 0..N-1 maps to the RTC stream index; NV12 input.
  void PushVideo(int display_index, const uint8_t* nv12, size_t size, int width,
                 int height, int64_t timestamp_us);
  // 48 kHz mono S16 PCM, exactly 10 ms per frame.
  void PushAudio(const uint8_t* pcm, size_t size, int64_t timestamp_us);

  // Viewer side: join the remote device's room as subscriber.
  bool JoinViewerRoom(const std::string& remote_id,
                      const std::string& viewer_uid, std::string* error);
  void LeaveViewerRoom(const std::string& remote_id);
  void SetViewerVolume(const std::string& remote_id, int volume);

  void SetVideoFrameCallback(VideoFrameCallback callback);
  void Shutdown();

 private:
  RtcMedia();
  RtcMedia(const RtcMedia&) = delete;
  RtcMedia& operator=(const RtcMedia&) = delete;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace rtc
}  // namespace crossdesk

#endif
