/**
 * @file src/platform/linux/webos/webos_helper.cpp
 * @brief Runs the vpcap helper (TV-native capture + LG hardware H.264 encoder).
 */
#include "webos.h"

#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <poll.h>
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/wait.h>
#include <unistd.h>

#include "src/logging.h"

extern char **environ;

using namespace std::literals;

namespace platf::webos {

  namespace {
    constexpr std::size_t max_queued_units = 16;
    constexpr std::uint32_t max_unit_size = 16 * 1024 * 1024;

    bool set_nonblock(int fd) {
      int flags = ::fcntl(fd, F_GETFL, 0);
      return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
    }

    bool read_exact_or_stop(int fd, int stop_ev, void *buf, std::size_t n) {
      auto *p = static_cast<std::uint8_t *>(buf);
      while (n) {
        pollfd pfds[2] {
          {stop_ev, POLLIN, 0},
          {fd, POLLIN, 0},
        };
        int pr = ::poll(pfds, 2, -1);
        if (pr < 0) {
          if (errno == EINTR) {
            continue;
          }
          return false;
        }
        if (pfds[0].revents & (POLLIN | POLLERR | POLLNVAL)) {
          return false;
        }
        if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
          auto r = ::read(fd, p, n);
          if (r < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
              continue;
            }
            return false;
          }
          if (r == 0) {
            return false;
          }
          p += r;
          n -= (std::size_t) r;
        } else if (pfds[1].revents & POLLNVAL) {
          return false;
        }
      }
      return true;
    }
  }  // namespace

  std::string helper_path() {
    if (auto env = std::getenv("VIBEPOLLO_VPCAP"); env && *env) {
      return env;
    }
    std::error_code ec;
    auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec) {
      return (exe.parent_path() / "vpcap").string();
    }
    return "vpcap";
  }

  helper_t::helper_t(const helper_params_t &params):
      params_ {params} {
  }

  helper_t::~helper_t() {
    stop();
  }

  bool helper_t::start() {
    // request_idr() may write to vpcap after it exited; that must not kill the server.
    std::signal(SIGPIPE, SIG_IGN);
    int in_pipe[2] {-1, -1}, out_pipe[2] {-1, -1}, err_pipe[2] {-1, -1};
    int ev = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (ev < 0 || pipe2(in_pipe, O_CLOEXEC) || pipe2(out_pipe, O_CLOEXEC) || pipe2(err_pipe, O_CLOEXEC)) {
      BOOST_LOG(error) << "webOS: pipe()/eventfd() failed: "sv << std::strerror(errno);
      if (ev >= 0) ::close(ev);
      for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1], err_pipe[0], err_pipe[1]}) {
        if (fd >= 0) ::close(fd);
      }
      return false;
    }

    const auto path = helper_path();
    auto w = std::to_string(params_.width), h = std::to_string(params_.height);
    auto f = std::to_string(params_.framerate), b = std::to_string(params_.bitrate_kbps * 1000);
    auto d = std::to_string(params_.dump_location);
    std::vector<char *> argv {
      const_cast<char *>(path.c_str()),
      const_cast<char *>("-w"), w.data(),
      const_cast<char *>("-h"), h.data(),
      const_cast<char *>("-f"), f.data(),
      const_cast<char *>("-b"), b.data(),
      const_cast<char *>("-d"), d.data(),
      nullptr
    };

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in_pipe[0], 0);
    posix_spawn_file_actions_adddup2(&fa, out_pipe[1], 1);
    posix_spawn_file_actions_adddup2(&fa, err_pipe[1], 2);

    // vpcap is a 32-bit binary that must use the TV's own loader and libraries,
    // so it must not inherit our bundled-library environment.
    std::vector<std::string> env_store;
    for (char **e = environ; e && *e; ++e) {
      std::string_view kv {*e};
      if (kv.starts_with("LD_LIBRARY_PATH=") || kv.starts_with("LD_PRELOAD=")) {
        continue;
      }
      env_store.emplace_back(kv);
    }
    std::vector<char *> envp;
    for (auto &s : env_store) {
      envp.push_back(s.data());
    }
    envp.push_back(nullptr);

    pid_t pid;
    int rc = posix_spawn(&pid, path.c_str(), &fa, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    if (rc != 0) {
      BOOST_LOG(error) << "webOS: could not start "sv << path << ": "sv << std::strerror(rc);
      ::close(ev);
      ::close(in_pipe[1]);
      ::close(out_pipe[0]);
      ::close(err_pipe[0]);
      return false;
    }

    set_nonblock(out_pipe[0]);
    set_nonblock(err_pipe[0]);
    pid_ = pid;
    {
      std::lock_guard lg {in_mtx_};
      in_fd_ = in_pipe[1];
    }
    out_fd_ = out_pipe[0];
    err_fd_ = err_pipe[0];
    stop_ev_ = ev;
    stream_width_.store(0, std::memory_order_relaxed);
    stream_height_.store(0, std::memory_order_relaxed);
    {
      std::lock_guard lg {mtx_};
      alive_ = true;
      queue_.clear();
    }
    BOOST_LOG(info) << "webOS: started vpcap (pid "sv << pid_ << ") "sv << params_.width << 'x' << params_.height
                    << '@' << params_.framerate << ' ' << params_.bitrate_kbps << " kbps"sv;
    reader_ = std::thread {&helper_t::reader_loop, this};
    err_reader_ = std::thread {&helper_t::stderr_loop, this};
    return true;
  }

  void helper_t::stop() {
    if (pid_ > 0) {
      send("Q\n");
      auto reap_for = [&](std::chrono::milliseconds limit) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (pid_ > 0) {
          int status = 0;
          pid_t w = ::waitpid(pid_, &status, WNOHANG);
          if (w == pid_ || (w < 0 && errno == ECHILD)) {
            pid_ = -1;
            return true;
          }
          if (w < 0 && errno == EINTR) {
            continue;
          }
          if (std::chrono::steady_clock::now() >= deadline) {
            return false;
          }
          std::this_thread::sleep_for(20ms);
        }
        return true;
      };
      // Give vpcap a moment to release vtcapture cleanly, then force it with bounded waits.
      if (!reap_for(1000ms) && pid_ > 0) {
        ::kill(pid_, SIGTERM);
        if (!reap_for(1000ms) && pid_ > 0) {
          BOOST_LOG(warning) << "webOS: vpcap hung after SIGTERM, sending SIGKILL"sv;
          ::kill(pid_, SIGKILL);
          if (!reap_for(1000ms)) {
            BOOST_LOG(error) << "webOS: vpcap did not exit within 1s after SIGKILL"sv;
          }
          pid_ = -1;
        }
      }
    }
    {
      std::lock_guard lg {in_mtx_};
      if (in_fd_ >= 0) {
        ::close(in_fd_);
        in_fd_ = -1;
      }
    }
    // Wake both poll()-based reader threads BEFORE joining so a D-state vpcap
    // or leaked child holding stdout/stderr open can never deadlock stop().
    if (stop_ev_ >= 0) {
      std::uint64_t one = 1;
      [[maybe_unused]] auto ignored = ::write(stop_ev_, &one, sizeof one);
    }
    if (reader_.joinable()) {
      reader_.join();
    }
    if (err_reader_.joinable()) {
      err_reader_.join();
    }
    if (out_fd_ >= 0) {
      ::close(out_fd_);
      out_fd_ = -1;
    }
    if (err_fd_ >= 0) {
      ::close(err_fd_);
      err_fd_ = -1;
    }
    if (stop_ev_ >= 0) {
      ::close(stop_ev_);
      stop_ev_ = -1;
    }
    std::lock_guard lg {mtx_};
    alive_ = false;
    cv_.notify_all();
  }

  bool helper_t::running() const {
    std::lock_guard lg {mtx_};
    return alive_;
  }

  bool helper_t::send(const char *line) {
    std::lock_guard lg {in_mtx_};
    if (in_fd_ < 0) {
      return false;
    }
    auto n = std::strlen(line);
    return ::write(in_fd_, line, n) == (ssize_t) n;
  }

  void helper_t::request_idr() {
    send("I\n");
  }

  void helper_t::reader_loop() {
    for (;;) {
      std::uint8_t hdr[20];
      if (!read_exact_or_stop(out_fd_, stop_ev_, hdr, sizeof hdr)) {
        break;
      }
      if (std::memcmp(hdr, "VPCF", 4) != 0) {
        BOOST_LOG(error) << "webOS: vpcap output out of sync"sv;
        break;
      }
      std::uint32_t size, flags;
      std::uint64_t cap_us;
      std::memcpy(&size, hdr + 4, 4);
      std::memcpy(&flags, hdr + 8, 4);
      std::memcpy(&cap_us, hdr + 12, 8);
      if (size > max_unit_size) {
        BOOST_LOG(error) << "webOS: oversized access unit ("sv << size << " bytes)"sv;
        break;
      }
      access_unit_t au;
      au.data.resize(size);
      if (!read_exact_or_stop(out_fd_, stop_ev_, au.data.data(), size)) {
        break;
      }
      au.idr = flags & 1;
      // vpcap stamps CLOCK_MONOTONIC, which is what steady_clock uses on Linux.
      au.captured_at = std::chrono::steady_clock::time_point {std::chrono::microseconds {cap_us}};

      bool ask_idr = false;
      {
        std::lock_guard lg {mtx_};
        if (queue_.size() >= max_queued_units) {
          // The consumer stalled. Dropping a P-frame breaks the reference chain,
          // so flush everything and restart from a fresh IDR.
          queue_.clear();
          need_idr_ = true;
          ask_idr = true;
        }
        if (need_idr_ && !au.idr) {
          // Discard until the stream restarts on an IDR.
        } else {
          need_idr_ = false;
          queue_.push_back(std::move(au));
          ++produced_;
        }
      }
      if (ask_idr) {
        BOOST_LOG(warning) << "webOS: encoder output backed up; requesting IDR"sv;
        request_idr();
      }
      cv_.notify_all();
    }
    std::lock_guard lg {mtx_};
    alive_ = false;
    cv_.notify_all();
  }

  void helper_t::stderr_loop() {
    std::string line;
    char buf[512];
    for (;;) {
      pollfd pfds[2] {
        {stop_ev_, POLLIN, 0},
        {err_fd_, POLLIN, 0},
      };
      int pr = ::poll(pfds, 2, -1);
      if (pr < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      if (pfds[0].revents & (POLLIN | POLLERR | POLLNVAL)) {
        break;
      }
      if (!(pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
        if (pfds[1].revents & POLLNVAL) {
          break;
        }
        continue;
      }
      auto r = ::read(err_fd_, buf, sizeof buf);
      if (r < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
          continue;
        }
        break;
      }
      if (r == 0) {
        break;
      }
      for (ssize_t i = 0; i < r; ++i) {
        if (buf[i] == '\n') {
          // vendor libraries print a lot of noise prefixed with '['; keep ours.
          if (line.starts_with("[vpcap]")) {
            int w, h;
            if (std::sscanf(line.c_str(), "[vpcap] READY %dx%d", &w, &h) == 2) {
              stream_width_.store(w, std::memory_order_relaxed);
              stream_height_.store(h, std::memory_order_relaxed);
            }
            BOOST_LOG(info) << "webOS: "sv << line;
          } else if (!line.empty()) {
            BOOST_LOG(verbose) << "webOS vendor: "sv << line;
          }
          line.clear();
        } else if (line.size() < 2048) {
          line.push_back(buf[i]);
        }
      }
    }
  }

  bool helper_t::wait_available(std::chrono::milliseconds timeout) {
    std::unique_lock ul {mtx_};
    return cv_.wait_for(ul, timeout, [this] {
      return !queue_.empty() || !alive_;
    }) && !queue_.empty();
  }

  bool helper_t::pop(access_unit_t &out, std::chrono::milliseconds timeout) {
    std::unique_lock ul {mtx_};
    if (!cv_.wait_for(ul, timeout, [this] {
          return !queue_.empty() || !alive_;
        })) {
      return false;
    }
    if (queue_.empty()) {
      return false;
    }
    out = std::move(queue_.front());
    queue_.pop_front();
    return true;
  }

  std::uint64_t helper_t::wait_produced(std::uint64_t seen, std::chrono::milliseconds timeout) {
    std::unique_lock ul {mtx_};
    cv_.wait_for(ul, timeout, [&] {
      return produced_ > seen || !alive_;
    });
    return produced_;
  }

  std::size_t helper_t::queued() const {
    std::lock_guard lg {mtx_};
    return queue_.size();
  }

}  // namespace platf::webos
