/**
 * @file src/platform/linux/webos/webos_audio.cpp
 * @brief webOS audio capture: bounded capture from TV output paths.
 *
 * The TV's own arecord or parec reads an explicit output path and
 * pipes S16LE 48 kHz stereo to us; Vibepollo does the Opus encoding.
 * Device: $VIBEPOLLO_WEBOS_AUDIO_DEV (auto, monitor, none or an explicit ALSA device).
 */
#include "webos.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "src/logging.h"
#include "src/platform/audio.h"

extern char **environ;

using namespace std::literals;

namespace platf::webos {

  namespace {
    bool set_nonblock(int fd) {
      int flags = ::fcntl(fd, F_GETFL, 0);
      return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
    }

    pid_t spawn_audio_child(const char *path, char *const argv[], char *const envp[], int stdout_fd, int &err_out) {
      int exec_err_pipe[2] {-1, -1};
      if (pipe2(exec_err_pipe, O_CLOEXEC) != 0) {
        err_out = errno;
        return -1;
      }
      const pid_t parent_pid = ::getpid();
      sigset_t empty;
      sigemptyset(&empty);

      pid_t pid = ::fork();
      if (pid < 0) {
        err_out = errno;
        ::close(exec_err_pipe[0]);
        ::close(exec_err_pipe[1]);
        return -1;
      }
      if (pid == 0) {
        ::close(exec_err_pipe[0]);
        ::setpgid(0, 0);
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (::getppid() != parent_pid) {
          ::_exit(127);
        }
        ::sigprocmask(SIG_SETMASK, &empty, nullptr);
        ::signal(SIGTERM, SIG_DFL);
        ::signal(SIGINT, SIG_DFL);
        ::signal(SIGPIPE, SIG_DFL);
        ::signal(SIGHUP, SIG_DFL);
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
          ::dup2(devnull, 0);
          ::dup2(devnull, 2);
          if (devnull > 2) {
            ::close(devnull);
          }
        }
        if (::dup2(stdout_fd, 1) < 0) {
          int e = errno;
          [[maybe_unused]] auto ignored = ::write(exec_err_pipe[1], &e, sizeof e);
          ::_exit(127);
        }
        ::execve(path, argv, envp);
        int e = errno;
        [[maybe_unused]] auto ignored = ::write(exec_err_pipe[1], &e, sizeof e);
        ::_exit(127);
      }

      ::setpgid(pid, pid);
      ::close(exec_err_pipe[1]);
      int child_err = 0;
      ssize_t r = 0;
      do {
        r = ::read(exec_err_pipe[0], &child_err, sizeof child_err);
      } while (r < 0 && errno == EINTR);
      ::close(exec_err_pipe[0]);
      if (r == sizeof child_err) {
        int st = 0;
        while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        err_out = child_err;
        return -1;
      }
      err_out = 0;
      return pid;
    }

    class arecord_mic_t: public mic_t {
    public:
      arecord_mic_t(int channels, std::uint32_t sample_rate, std::uint32_t frame_size):
          channels_ {channels},
          sample_rate_ {sample_rate},
          frame_size_ {frame_size} {
        pcm_.resize(frame_size * 2);
        stop_ev_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (auto env = std::getenv("VIBEPOLLO_WEBOS_AUDIO_DEV"); env && *env) {
          device_ = env;
        }
        automatic_ = device_ == "auto";
        monitor_ = device_ == "monitor";
        if (device_ != "none") {
          start();
        }
      }

      ~arecord_mic_t() override {
        if (stop_ev_ >= 0) {
          std::uint64_t one = 1;
          [[maybe_unused]] auto ignored = ::write(stop_ev_, &one, sizeof one);
        }
        stop();
        if (stop_ev_ >= 0) {
          ::close(stop_ev_);
          stop_ev_ = -1;
        }
      }

      capture_e sample(std::vector<float> &frame_buffer) override {
        const std::size_t want = pcm_.size() * sizeof(std::int16_t);
        bool have = fd_ >= 0 && read_frame(want);
        if (have && automatic_ && !monitor_) {
          mixer_ever_read_ = true;
        }
        if (have && automatic_ && !confirmed_) {
          // Inspect startup only. Do not change sources during a later quiet scene.
          // Ignore isolated clicks and near-zero mixer noise.
          std::uint64_t power = 0;
          for (std::int32_t x : pcm_) {
            power += x * x;
          }
          observed_ += frame_size_;
          if (power >= 32ull * 32 * pcm_.size()) {
            audible_ += frame_size_;
          }
          if (audible_ >= sample_rate_ / 10) {
            confirmed_ = true;
            was_confirmed_ = true;
          } else if (observed_ >= 2ull * sample_rate_) {
            if (!monitor_ && !probed_monitor_) {
              BOOST_LOG(info) << "webOS audio: quiet mixer at startup, probing the output monitor"sv;
              probed_monitor_ = true;
              stop();
              monitor_ = true;
              start(false);
            } else if (monitor_ && !mixer_failed_ && !returned_to_mixer_) {
              // Both mixer and monitor were quiet at startup (e.g. menu or paused HDMI).
              // Return to the LG mixer and stay there so HDMI audio works once playback starts.
              BOOST_LOG(info) << "webOS audio: output monitor also quiet, returning to the LG mixer"sv;
              returned_to_mixer_ = true;
              stop();
              monitor_ = false;
              start(false);
              confirmed_ = true;
              was_confirmed_ = true;
            } else {
              // Either the LG mixer already failed on this TV or probe already finished; stay here.
              BOOST_LOG(info) << "webOS audio: keeping current audio source after startup probe"sv;
              confirmed_ = true;
              was_confirmed_ = true;
            }
          }
        }
        if (!have) {
          if (automatic_ && !monitor_ && !mixer_ever_read_) {
            mixer_failed_ = true;
          }
          // No device (or it stalled): deliver real-time silence so the stream stays up.
          std::fill(pcm_.begin(), pcm_.end(), 0);
          std::this_thread::sleep_for(std::chrono::microseconds {1000000ll * frame_size_ / sample_rate_});
          if (device_ != "none" && attempts_ < max_attempts && fd_ < 0 &&
              std::chrono::steady_clock::now() >= retry_at_) {
            if (automatic_ && !was_confirmed_) {
              if (!monitor_ || !mixer_failed_) {
                monitor_ = !monitor_;
              }
            }
            start(true);
            if (was_confirmed_) {
              confirmed_ = true;
            }
          }
        }
        const std::size_t frames = std::min<std::size_t>(frame_size_, frame_buffer.size() / channels_);
        std::fill(frame_buffer.begin(), frame_buffer.end(), 0.0f);
        for (std::size_t i = 0; i < frames; ++i) {
          const float l = pcm_[i * 2] / 32768.0f;
          const float r = pcm_[i * 2 + 1] / 32768.0f;
          if (channels_ == 1) {
            frame_buffer[i] = (l + r) * 0.5f;
          } else {
            // front-left / front-right are the first two channels of every Moonlight layout
            frame_buffer[i * channels_] = l;
            frame_buffer[i * channels_ + 1] = r;
          }
        }
        return capture_e::ok;
      }

    private:
      bool read_frame(std::size_t want) {
        auto *p = reinterpret_cast<std::uint8_t *>(pcm_.data());
        std::size_t got = 0;
        const auto until = std::chrono::steady_clock::now() + 500ms;
        while (got < want) {
          pollfd pfds[2] {
            {stop_ev_, POLLIN, 0},
            {fd_, POLLIN, 0},
          };
          const nfds_t nfds = stop_ev_ >= 0 ? 2 : 1;
          pollfd *start_pfd = stop_ev_ >= 0 ? pfds : &pfds[1];
          const auto left = std::chrono::ceil<std::chrono::milliseconds>(until - std::chrono::steady_clock::now());
          int pr = left.count() > 0 ? ::poll(start_pfd, nfds, static_cast<int>(left.count())) : 0;
          if (pr <= 0) {
            if (pr < 0 && errno == EINTR) {
              continue;
            }
            BOOST_LOG(warning) << "webOS audio: capture stalled"sv;
            stop();
            return false;
          }
          if (stop_ev_ >= 0 && (pfds[0].revents & (POLLIN | POLLERR | POLLNVAL))) {
            stop();
            return false;
          }
          auto r = ::read(fd_, p + got, want - got);
          if (r < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
              continue;
            }
            BOOST_LOG(warning) << "webOS audio: capture ended"sv;
            stop();
            return false;
          }
          if (r == 0) {
            BOOST_LOG(warning) << "webOS audio: capture ended"sv;
            stop();
            return false;
          }
          got += (std::size_t) r;
        }
        return true;
      }

      void start(bool count_attempt = true) {
        if (count_attempt) {
          if (attempts_ >= max_attempts) {
            return;
          }
          ++attempts_;
        }
        observed_ = audible_ = 0;
        confirmed_ = false;
        retry_at_ = std::chrono::steady_clock::now() + 1s;
        const std::string dev = monitor_ ? "pcm_output.monitor" :
                                automatic_ ? "hw:CARD=LGSIC,DEV=2" : device_;
        int out_pipe[2];
        if (pipe2(out_pipe, O_CLOEXEC)) {
          return;
        }
        auto rate = std::to_string(sample_rate_);
        // Never use the system default recording device. Only monitor the named sink.
        const char *env_bin = monitor_ ? std::getenv("VIBEPOLLO_WEBOS_PAREC") : std::getenv("VIBEPOLLO_WEBOS_ARECORD");
        const char *path = (env_bin && *env_bin) ? env_bin : (monitor_ ? "/usr/bin/parec" : "/usr/bin/arecord");
        std::vector<std::string> args;
        if (monitor_) {
          args = {"parec", "--server=unix:/var/run/pulse/native", "--device=" + dev,
                  "--raw", "--format=s16le", "--channels=2", "--rate=" + rate, "--latency-msec=20"};
        } else {
          args = {"arecord", "-q", "-D", dev, "-f", "S16_LE", "-r", rate,
                  "-c", "2", "-t", "raw", "--buffer-time=40000"};
        }
        std::vector<char *> argv;
        for (auto &arg : args) {
          argv.push_back(arg.data());
        }
        argv.push_back(nullptr);
        // TV-native binary: must not see our bundled libraries.
        std::vector<std::string> env_store;
        for (char **e = environ; e && *e; ++e) {
          std::string_view kv {*e};
          if (!kv.starts_with("LD_LIBRARY_PATH=") && !kv.starts_with("LD_PRELOAD=")) {
            env_store.emplace_back(kv);
          }
        }
        std::vector<char *> envp;
        for (auto &s : env_store) {
          envp.push_back(s.data());
        }
        envp.push_back(nullptr);
        int spawn_err = 0;
        pid_t pid = spawn_audio_child(path, argv.data(), envp.data(), out_pipe[1], spawn_err);
        ::close(out_pipe[1]);
        if (pid < 0) {
          BOOST_LOG(warning) << "webOS audio: cannot start capture: "sv << std::strerror(spawn_err);
          ::close(out_pipe[0]);
          return;
        }
        set_nonblock(out_pipe[0]);
        pid_ = pid;
        fd_ = out_pipe[0];
        BOOST_LOG(info) << "webOS audio: capturing "sv << dev << " (S16LE "sv << sample_rate_ << " Hz stereo)"sv;
      }

      void stop() {
        if (fd_ >= 0) {
          ::close(fd_);
          fd_ = -1;
        }
        if (pid_ > 0) {
          const pid_t pgid = pid_;
          ::kill(-pgid, SIGTERM);
          ::kill(pgid, SIGTERM);
          const auto deadline = std::chrono::steady_clock::now() + 500ms;
          while (true) {
            int st = 0;
            pid_t w = ::waitpid(pid_, &st, WNOHANG);
            if (w == pid_ || (w < 0 && errno == ECHILD)) {
              break;
            }
            if (w < 0 && errno == EINTR) {
              continue;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
              BOOST_LOG(warning) << "webOS audio: capture helper hung after SIGTERM, sending SIGKILL"sv;
              ::kill(-pgid, SIGKILL);
              ::kill(pgid, SIGKILL);
              const auto kill_deadline = std::chrono::steady_clock::now() + 500ms;
              while (std::chrono::steady_clock::now() < kill_deadline) {
                w = ::waitpid(pid_, &st, WNOHANG);
                if (w == pid_ || (w < 0 && errno == ECHILD)) {
                  break;
                }
                std::this_thread::sleep_for(10ms);
              }
              break;
            }
            std::this_thread::sleep_for(10ms);
          }
          pid_ = -1;
        }
      }

      static constexpr unsigned max_attempts = 5;
      unsigned attempts_ = 0;
      std::string device_ = "auto";
      bool automatic_ = false, monitor_ = false, confirmed_ = false;
      bool was_confirmed_ = false, mixer_ever_read_ = false, mixer_failed_ = false;
      bool probed_monitor_ = false, returned_to_mixer_ = false;
      int channels_;
      std::uint32_t sample_rate_;
      std::uint32_t frame_size_;
      std::vector<std::int16_t> pcm_;
      pid_t pid_ = -1;
      int fd_ = -1;
      int stop_ev_ = -1;
      std::uint64_t observed_ = 0, audible_ = 0;
      std::chrono::steady_clock::time_point retry_at_;
    };

    class audio_control_impl_t: public audio_control_t {
    public:
      int set_sink(const std::string &sink) override {
        return 0;
      }

      std::unique_ptr<mic_t> microphone(const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size, bool continuous, bool host_audio_enabled) override {
        return std::make_unique<arecord_mic_t>(channels, sample_rate, frame_size);
      }

      bool is_sink_available(const std::string &sink) override {
        return true;
      }

      std::optional<sink_t> sink_info() override {
        sink_t sink;
        sink.host = "webos";
        return sink;
      }
    };
  }  // namespace

  std::unique_ptr<audio_control_t> make_audio_control() {
    return std::make_unique<audio_control_impl_t>();
  }

}  // namespace platf::webos
