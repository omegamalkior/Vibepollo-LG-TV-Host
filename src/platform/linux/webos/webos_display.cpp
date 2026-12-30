/**
 * @file src/platform/linux/webos/webos_display.cpp
 * @brief webOS display: drives vpcap and turns its output into capture ticks.
 */
#include "webos.h"

#include <algorithm>
#include <atomic>

#include "src/config.h"
#include "src/logging.h"
#include "src/video.h"

using namespace std::literals;

namespace platf::webos {

  namespace {
    // The TV's hardware encoder accepts at most 1920x1080 input.
    constexpr int max_width = 1920;
    constexpr int max_height = 1080;

    /// Fit the client's requested size into 1920x1080, keeping the aspect ratio.
    void fit_size(int req_w, int req_h, int &w, int &h) {
      w = req_w > 0 ? req_w : 1280;
      h = req_h > 0 ? req_h : 720;
      if (w > max_width || h > max_height) {
        const double scale = std::min(double(max_width) / w, double(max_height) / h);
        w = int(w * scale);
        h = int(h * scale);
      }
      w = std::max(320, w & ~15);
      h = std::max(180, h & ~1);
    }

    int env_int(const char *name, int fallback) {
      if (auto v = std::getenv(name); v && *v) {
        return std::atoi(v);
      }
      return fallback;
    }
  }  // namespace

  display_t::display_t(const ::video::config_t &config) {
    fit_size(config.width, config.height, params_.width, params_.height);
    params_.framerate = std::clamp(config.framerate > 0 ? config.framerate : 60, 10, 60);
    params_.bitrate_kbps = std::clamp(config.bitrate > 0 ? config.bitrate : 20000, 500, 40000);
    params_.dump_location = env_int("VIBEPOLLO_WEBOS_DUMP", 2);

    // Match capture dimensions so absolute mouse/touch covers 100% of the TV screen
    // at every negotiated resolution (e.g. 360p, 720p60, 1080p30).
    env_width = env_logical_width = params_.width;
    env_height = env_logical_height = params_.height;
    width = logical_width = params_.width;
    height = logical_height = params_.height;
    offset_x = offset_y = 0;
  }

  display_t::~display_t() {
    std::lock_guard lg {helper_mtx_};
    if (helper_) {
      helper_->stop();
      helper_.reset();
    }
  }

  std::shared_ptr<helper_t> display_t::helper() {
    std::lock_guard lg {helper_mtx_};
    return helper_;
  }

  bool display_t::is_codec_supported(std::string_view name, const ::video::config_t &config) {
    // Only H.264 SDR 4:2:0 comes out of the LG encoder.
    return config.videoFormat == 0 && !config.dynamicRange && config.chromaSamplingType == 0;
  }

  std::shared_ptr<img_t> display_t::alloc_img() {
    auto img = std::make_shared<img_t>();
    img->width = width;
    img->height = height;
    img->pixel_pitch = 0;
    img->row_pitch = 0;
    return img;
  }

  int display_t::dummy_img(img_t *img) {
    return 0;
  }

  capture_e display_t::capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) {
    // Shared across display re-creations and client reconnects. Rapid crash-loops
    // trip the 5-failure latch (preserving Dec 8-9 TV reboot protection); sustained
    // healthy streaming (>= 60s with delivered frames) resets the counter so spaced
    // HDMI/standby transitions never permanently brick capture.
    static std::atomic_flag busy = ATOMIC_FLAG_INIT;
    if (busy.test_and_set(std::memory_order_acquire)) {
      return capture_e::error;
    }
    auto release_capture = util::fail_guard([]() { busy.clear(std::memory_order_release); });
    static unsigned failures = 0;  // accessed only while holding busy
    constexpr unsigned limit = 5;
    const auto reset_window = std::chrono::seconds {std::max(1, env_int("VIBEPOLLO_WEBOS_RESET_SEC", 60))};
    const std::uint64_t min_healthy_frames = static_cast<std::uint64_t>(std::max(1, env_int("VIBEPOLLO_WEBOS_RESET_FRAMES", 60)));
    if (failures >= limit) {
      return capture_e::error;
    }
    const auto failed = [limit]() {
      if (++failures >= limit) {
        BOOST_LOG(error) << "webOS: capture disabled after five helper failures. Check the cause, then stop and start Vibepollo."sv;
        return capture_e::error;
      }
      BOOST_LOG(error) << "webOS: vpcap failure "sv << failures << " of "sv << limit;
      return capture_e::reinit;
    };
    if (failures) {
      std::this_thread::sleep_for(std::chrono::milliseconds {500 * failures});
    }
    auto helper = std::make_shared<helper_t>(params_);
    if (!helper->start()) {
      failed();
      return capture_e::error;
    }
    {
      std::lock_guard lg {helper_mtx_};
      helper_ = helper;
    }
    auto stop_helper = util::fail_guard([&]() {
      std::lock_guard lg {helper_mtx_};
      helper_.reset();
      helper->stop();
    });

    std::uint64_t seen = 0;
    const auto stream_start = std::chrono::steady_clock::now();
    auto last_tick = stream_start;
    while (true) {
      const auto produced = helper->wait_produced(seen, 200ms);
      if (!helper->running()) {
        return failed();
      }
      const auto now = std::chrono::steady_clock::now();
      const bool fresh = produced > seen;
      // Keep the encode loop awake on a static picture too.
      if (!fresh && now - last_tick < 200ms) {
        continue;
      }
      seen = produced;
      last_tick = now;
      if (failures > 0 && seen >= min_healthy_frames && (now - stream_start) >= reset_window) {
        BOOST_LOG(info) << "webOS: capture healthy for "sv << reset_window.count() << "s, resetting failure counter"sv;
        failures = 0;
      }

      std::shared_ptr<img_t> img;
      if (!pull_free_image_cb(img) || !img) {
        return capture_e::interrupted;
      }
      img->frame_timestamp = now;
      img->host_processing_timestamp = now;
      if (!push_captured_image_cb(std::move(img), fresh)) {
        return capture_e::ok;
      }
    }
  }

  std::shared_ptr<platf::display_t> make_display(const ::video::config_t &config) {
    return std::make_shared<display_t>(config);
  }

  std::vector<std::string> display_names() {
    return {"webos"};
  }

}  // namespace platf::webos
