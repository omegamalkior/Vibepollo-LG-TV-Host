/**
 * @file src/platform/linux/webos/webos.h
 * @brief LG webOS TV capture + hardware encode backend.
 *
 * The TV's capture (libvtcapture) and hardware H.264 encoder (GStreamer
 * "lxvideoenc") are 32-bit vendor libraries. They run in a separate helper
 * process (`vpcap`) that streams encoded access units to us over a pipe.
 * Vibepollo itself only forwards those access units to Moonlight.
 */
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "src/platform/audio.h"
#include "src/platform/common.h"

namespace platf::webos {

  /// One encoded H.264 access unit produced by vpcap.
  struct access_unit_t {
    std::vector<std::uint8_t> data;
    bool idr = false;
    std::chrono::steady_clock::time_point captured_at;
  };

  struct helper_params_t {
    int width = 1280;
    int height = 720;
    int framerate = 60;
    int bitrate_kbps = 20000;
    int dump_location = 2;  ///< vtcapture dump location (2 = display output)
  };

  /// Owns the vpcap child process and its output queue.
  class helper_t {
  public:
    explicit helper_t(const helper_params_t &params);
    ~helper_t();

    bool start();
    void stop();
    bool running() const;

    /// Waits up to @p timeout for the next access unit, in stream order.
    bool pop(access_unit_t &out, std::chrono::milliseconds timeout);
    bool wait_available(std::chrono::milliseconds timeout);
    /// Waits until more than @p seen units were produced; returns the produced count.
    std::uint64_t wait_produced(std::uint64_t seen, std::chrono::milliseconds timeout);
    std::size_t queued() const;

    void request_idr();

    const helper_params_t &params() const {
      return params_;
    }

    int stream_width() const {
      return stream_width_.load(std::memory_order_relaxed);
    }

    int stream_height() const {
      return stream_height_.load(std::memory_order_relaxed);
    }

  private:
    void reader_loop();
    void stderr_loop();
    bool send(const char *line);

    helper_params_t params_;
    pid_t pid_ = -1;
    int in_fd_ = -1;  ///< our write end -> vpcap stdin
    int out_fd_ = -1;  ///< vpcap stdout -> us
    int err_fd_ = -1;  ///< vpcap stderr -> log
    int stop_ev_ = -1;  ///< eventfd signaled in stop() to wake poll() loops
    std::thread reader_;
    std::thread err_reader_;
    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<access_unit_t> queue_;
    bool alive_ = false;
    bool need_idr_ = false;
    std::uint64_t produced_ = 0;
    std::atomic<int> stream_width_ {0};
    std::atomic<int> stream_height_ {0};
    std::mutex in_mtx_;  ///< guards in_fd_ across request_idr() and stop()
  };

  /// Path of the vpcap helper binary.
  std::string helper_path();

  /// The display_t of the webOS backend: images are timing ticks only; the
  /// encoded data stays in stream order inside the helper queue.
  class display_t: public platf::display_t {
  public:
    explicit display_t(const ::video::config_t &config);
    ~display_t() override;

    capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) override;
    std::shared_ptr<img_t> alloc_img() override;
    int dummy_img(img_t *img) override;

    bool is_codec_supported(std::string_view name, const ::video::config_t &config) override;

    std::shared_ptr<helper_t> helper();

  private:
    helper_params_t params_;
    std::mutex helper_mtx_;
    std::shared_ptr<helper_t> helper_;
  };

  std::shared_ptr<platf::display_t> make_display(const ::video::config_t &config);
  std::vector<std::string> display_names();

  std::unique_ptr<audio_control_t> make_audio_control();

}  // namespace platf::webos
