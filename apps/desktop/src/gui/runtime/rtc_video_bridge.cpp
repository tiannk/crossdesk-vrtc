/*
 * Volcengine RTC frame delivery. Decoded remote screen frames arrive here as
 * packed NV12 and enter the same presentation path MiniRTC video used:
 * native renderer first, CPU front/back buffers as the fallback.
 */

#include <cstring>
#include <memory>
#include <mutex>

#include "platform/video_renderer.h"
#include "runtime/gui_runtime.h"

namespace crossdesk {

void GuiRuntime::OnRtcVideoFrameReceived(const std::string& remote_id,
                                         int display_index,
                                         const uint8_t* nv12, size_t size,
                                         int width, int height,
                                         int64_t timestamp_us) {
  (void)display_index;
  (void)timestamp_us;
  auto props = FindRemoteSession(remote_id);
  if (!props || !props->connection_established_ || props->closing_) return;
  if (!nv12 || width <= 0 || height <= 0 || (width & 1) || (height & 1)) return;
  const size_t expected = static_cast<size_t>(width) * height * 3 / 2;
  if (size < expected) return;

  const auto timing_now = VideoLatencyFrame::Clock::now();
  // RTC frames carry no MiniRTC capture timestamp; cadence still works with
  // an invalid capture time.
  const auto timing = props->video_latency_->Frame(0, 0, timing_now);
  props->received_video_stats_.Record(width, height, timing_now);

  // A wall-only session keeps only the dimensions.
  if (props->wall_managed_ && !props->stream_window_open_) {
    std::lock_guard lock(props->video_frame_mutex_);
    props->video_width_ = width;
    props->video_height_ = height;
    props->streaming_ = true;
    return;
  }

  auto renderer = props->GetVideoRenderer();
  if (renderer && renderer->IsActive()) {
    const auto result =
        renderer->SubmitNv12(remote_id, nv12, size, width, height, timing);
    if (result == VideoRenderer::SubmitResult::submitted) {
      {
        std::lock_guard lock(props->video_frame_mutex_);
        if (props->video_width_ != width || props->video_height_ != height) {
          props->render_rect_dirty_ = true;
        }
        props->video_width_ = width;
        props->video_height_ = height;
        props->video_size_ = size;
        // The renderer owns the live stream; drop stale CPU snapshots.
        props->front_frame_.reset();
        props->back_frame_.reset();
        props->thumbnail_frame_.reset();
        props->thumbnail_width_ = 0;
        props->thumbnail_height_ = 0;
        props->background_snapshot_time_ = {};
        ++props->video_frame_sequence_;
        props->streaming_ = true;
      }
      NotifyVideoFrameReady(*props);
      return;
    }
    if (result == VideoRenderer::SubmitResult::dropped ||
        result == VideoRenderer::SubmitResult::failed) {
      props->streaming_ = true;
      return;
    }
  }

  {
    std::lock_guard lock(props->video_frame_mutex_);
    if (!props->back_frame_ || props->back_frame_.use_count() != 1) {
      props->back_frame_ =
          std::make_shared<std::vector<unsigned char>>(expected);
    }
    if (props->back_frame_->size() != expected) {
      props->back_frame_->resize(expected);
    }
    std::memcpy(props->back_frame_->data(), nv12, expected);
    if (props->video_width_ != width || props->video_height_ != height) {
      props->render_rect_dirty_ = true;
    }
    props->video_width_ = width;
    props->video_height_ = height;
    props->video_size_ = expected;
    props->front_frame_.swap(props->back_frame_);
    props->video_frame_timing_ = timing;
    props->thumbnail_frame_ = props->front_frame_;
    props->thumbnail_width_ = width;
    props->thumbnail_height_ = height;
    ++props->video_frame_sequence_;
    props->streaming_ = true;
  }
  NotifyVideoFrameReady(*props);
}

}  // namespace crossdesk
