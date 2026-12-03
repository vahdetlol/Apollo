/**
 * @file src/platform/linux/evdi_grab.cpp
 * @brief CPU-side capture backend that consumes frames from an EVDI virtual
 *        display via libevdi and coordinates display isolation/restore across
 *        Linux desktop environments via DisplayBackend.
 */

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "display_backend.h"
#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
  #include "gnome_screencast.h"
#endif
#include "src/config.h"
#include "src/input.h"
#include "src/logging.h"
#include "src/nvhttp.h"
#include "src/platform/common.h"
#include "src/process.h"
#include "src/rtsp.h"
#include "src/stream.h"
#include "src/video.h"
#include "virtual_display.h"

using namespace std::literals;

namespace platf {

  namespace {

    constexpr uint32_t kDrmFormatXBGR8888 = 0x34324258u;
    constexpr uint32_t kDrmFormatABGR8888 = 0x34324241u;

    struct evdi_img_t: public img_t {
      std::vector<uint8_t> pixels;

      void resize(int image_width, int image_height, int stride) {
        width = image_width;
        height = image_height;
        row_pitch = stride;
        pixel_pitch = 4;
        pixels.resize(static_cast<size_t>(stride) * height);
        data = pixels.data();
      }
    };

    std::string apollo_cache_dir() {
      const char *home = std::getenv("HOME");
      if (!home) return {};
      std::string path = std::string(home) + "/.cache/apollo";
      ::mkdir(path.c_str(), 0700);
      return path;
    }

    std::string restore_layout_file() {
      auto dir = apollo_cache_dir();
      return dir.empty() ? std::string {} : dir + "/restore-layout.json";
    }

    std::string known_physicals_file() {
      auto dir = apollo_cache_dir();
      return dir.empty() ? std::string {} : dir + "/known-physicals.json";
    }

    nlohmann::json serialize_layout_entries(const std::vector<OutputLayoutEntry> &entries) {
      nlohmann::json arr = nlohmann::json::array();
      for (const auto &e : entries) {
        arr.push_back({
          {"name", e.name},
          {"vendor", e.vendor},
          {"product", e.product},
          {"serial", e.serial},
          {"mode_id", e.mode_id},
          {"x", e.x},
          {"y", e.y},
          {"width", e.width},
          {"height", e.height},
          {"refresh_mhz", e.refresh_mhz},
          {"scale", e.scale},
          {"transform", e.transform},
          {"primary", e.primary},
        });
      }
      return arr;
    }

    std::vector<OutputLayoutEntry> deserialize_layout_entries(const std::string &path) {
      std::vector<OutputLayoutEntry> out;
      if (path.empty()) return out;
      std::ifstream f(path);
      if (!f) return out;
      try {
        nlohmann::json arr;
        f >> arr;
        if (!arr.is_array()) return out;
        for (const auto &j : arr) {
          OutputLayoutEntry e;
          e.name = j.value("name", "");
          if (e.name.empty()) continue;
          e.vendor = j.value("vendor", "");
          e.product = j.value("product", "");
          e.serial = j.value("serial", "");
          e.mode_id = j.value("mode_id", "");
          e.x = j.value("x", 0);
          e.y = j.value("y", 0);
          e.width = j.value("width", 0);
          e.height = j.value("height", 0);
          e.refresh_mhz = j.value("refresh_mhz", 0);
          e.scale = j.value("scale", 1.0);
          e.transform = j.value("transform", 0u);
          e.primary = j.value("primary", false);
          out.push_back(std::move(e));
        }
      } catch (...) {
      }
      return out;
    }

    void write_layout_file(const std::string &path, const std::vector<OutputLayoutEntry> &entries) {
      if (path.empty() || entries.empty()) return;
      std::ofstream f(path, std::ios::trunc);
      if (!f) return;
      f << serialize_layout_entries(entries).dump(2) << '\n';
    }

    void persist_restore_layout(const std::vector<OutputLayoutEntry> &outputs) {
      write_layout_file(restore_layout_file(), outputs);
    }

    std::vector<OutputLayoutEntry> read_restore_layout() {
      return deserialize_layout_entries(restore_layout_file());
    }

    void clear_restore_layout() {
      auto p = restore_layout_file();
      if (!p.empty()) std::remove(p.c_str());
      // Remove legacy state files if present from earlier builds
      auto dir = apollo_cache_dir();
      if (!dir.empty()) {
        std::remove((dir + "/disabled-outputs").c_str());
        std::remove((dir + "/disabled-output-modes").c_str());
      }
    }

    void persist_known_physicals(const std::vector<OutputLayoutEntry> &outputs) {
      write_layout_file(known_physicals_file(), outputs);
    }

    std::vector<OutputLayoutEntry> read_known_physicals() {
      return deserialize_layout_entries(known_physicals_file());
    }

    std::vector<OutputLayoutEntry> merge_restore_targets(const std::vector<OutputLayoutEntry> &leftover,
                                                         const std::vector<OutputLayoutEntry> &snapshot) {
      std::vector<OutputLayoutEntry> merged = leftover;
      for (const auto &s : snapshot) {
        bool exists = std::any_of(merged.begin(), merged.end(), [&](const auto &e) {
          return e.name == s.name;
        });
        if (!exists) {
          merged.push_back(s);
        }
      }
      return merged;
    }

    class evdi_display_t: public display_t {
    public:
      evdi_display_t(const std::string &name, const video::config_t &config):
          display_name_(name),
          delay_(std::chrono::nanoseconds(1'000'000'000ll / std::max(config.framerate, 1))),
          requested_width_(config.width),
          requested_height_(config.height),
          requested_fps_(config.framerate > 0 ? config.framerate : 60),
          client_uuid_(config.client_uuid),
          backend_(create_display_backend()) {
      }

      bool init() {
        width = requested_width_;
        height = requested_height_;
        env_width = width;
        env_height = height;
        stride_ = width * 4;

        BOOST_LOG(info) << "[evdi_grab] Active display backend: " << backend_->name();

        // Poll briefly for the compositor to register the EVDI hotplug, and
        // ensure it is enabled if the compositor persisted a disabled state.
        {
          auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
          std::string evdi_name;
          bool found_and_enabled = false;
          while (std::chrono::steady_clock::now() < deadline) {
            CompositorLayout pre {};
            if (backend_->query_layout(pre) && !pre.evdi_output_name.empty()) {
              evdi_name = pre.evdi_output_name;
              if (pre.evdi_enabled) {
                found_and_enabled = true;
                break;
              }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
          }
          if (!found_and_enabled && !evdi_name.empty()) {
            BOOST_LOG(info) << "[evdi_grab] Pre-init: enabling EVDI '" << evdi_name
                            << "' in " << backend_->name();
            backend_->ensure_output_enabled(evdi_name);
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
          }
        }

        auto leftover = read_restore_layout();
        if (!leftover.empty()) {
          BOOST_LOG(info) << "[evdi_grab] Preserving pending restore snapshot ("
                          << leftover.size() << " outputs) across init/reinit";
        }

        CompositorLayout layout {};
        const bool layout_found = backend_->query_layout(layout);
        VDISPLAY::CapturedFrame probe {};
#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
        screencast_ = VDISPLAY::findGnomeScreencast(display_name_);
        native_screencast_ = static_cast<bool>(screencast_);
        if (!screencast_ && layout_found && layout.evdi_enabled && backend_->name() == "gnome-mutter") {
          screencast_ = gnome_screencast_t::start(layout.evdi_output_name);
          if (!screencast_) {
            BOOST_LOG(warning) << "[evdi_grab] Mutter capture unavailable; using libevdi";
          }
        }
        if (screencast_) {
          screencast_->initial_format(probe);
        } else
#endif
        {
          if (!start_evdi_capture()) {
            return false;
          }
          if (VDISPLAY::captureFrame(display_name_, &probe, 500) < 0) {
            BOOST_LOG(error) << "[evdi_grab] Initial captureFrame failed for " << display_name_;
            return false;
          }
        }

        if (probe.width > 0) width = probe.width;
        if (probe.height > 0) height = probe.height;
        env_width = width;
        env_height = height;
        stride_ = probe.stride > 0 ? probe.stride : width * 4;

        if (layout_found) {
          offset_x = layout.evdi_offset_x;
          offset_y = layout.evdi_offset_y;
          if (layout.other_enabled_outputs.empty() && offset_x == 0 && offset_y == 0) {
            env_width = width;
            env_height = height;
          } else {
            env_width = layout.total_width > 0 ? layout.total_width : width;
            env_height = layout.total_height > 0 ? layout.total_height : height;
          }
          evdi_output_name_ = layout.evdi_output_name;
          disabled_outputs_ = layout.other_enabled_outputs;

          BOOST_LOG(info) << "[evdi_grab] EVDI head '" << evdi_output_name_
                          << "' at offset (" << offset_x << ", " << offset_y
                          << "), desktop " << env_width << "x" << env_height;

          // If the compositor auto-restored a streaming layout that turned off
          // physical monitors before Apollo disabled them, recover them on exit.
          const auto known = read_known_physicals();
          std::vector<OutputLayoutEntry> previously_enabled;
          for (const auto &d : layout.other_disabled_outputs) {
            for (const auto &k : known) {
              if (k.name == d.name) {
                previously_enabled.push_back(k);
                break;
              }
            }
          }
          if (!previously_enabled.empty() && leftover.empty()) {
            persist_restore_layout(previously_enabled);
          } else if (previously_enabled.empty() && !layout.other_enabled_outputs.empty()) {
            persist_known_physicals(layout.other_enabled_outputs);
          }
        } else {
          BOOST_LOG(warning) << "[evdi_grab] Could not query compositor layout via "
                             << backend_->name() << "; using full-frame defaults";
        }

        BOOST_LOG(info) << "[evdi_grab] Capture initialized: " << width << "x"
                        << height << " stride=" << stride_;
        return true;
      }

      capture_e capture(const push_captured_image_cb_t &push_captured_image_cb,
                        const pull_free_image_cb_t &pull_free_image_cb,
                        bool * /*cursor*/) override {
        struct SplitDisableState {
          std::atomic<bool> inline_rollback_done {false};
          std::atomic<bool> in_flight {false};
          std::atomic<bool> abort_requested {false};
        };

        struct OutputRestoreGuard {
          std::shared_ptr<DisplayBackend> backend;
          bool armed {false};
          bool tiling_was_disabled {false};
          bool skip_for_reinit {false};
          std::shared_ptr<SplitDisableState> split {std::make_shared<SplitDisableState>()};
          std::string client_uuid;
          std::string evdi_output_name;
          int width {0};
          int height {0};

          ~OutputRestoreGuard() {
            if (skip_for_reinit) {
              BOOST_LOG(debug) << "[evdi_grab] Skipping restore guard for touch_port reinit";
              return;
            }

            const auto active = stream::session::active_session_count();
            if (active > 1) {
              BOOST_LOG(info) << "[evdi_grab] Another streaming session is active ("
                              << (active - 1) << " remaining) — deferring cleanup";
              return;
            }

            if (!client_uuid.empty() && !evdi_output_name.empty() &&
                width > 0 && height > 0 && backend) {
              auto cur = backend->read_output_scale(evdi_output_name);
              if (cur && *cur > 0.0) {
                if (nvhttp::update_client_evdi_scale(client_uuid, width, height, *cur)) {
                  BOOST_LOG(info) << "[evdi_grab] Saved EVDI scale " << *cur
                                  << " for client " << client_uuid
                                  << " @ " << width << "x" << height;
                }
              }
            }

            if (tiling_was_disabled && backend) {
              if (backend->restore_tiling()) {
                BOOST_LOG(info) << "[evdi_grab] Restored compositor tiling";
              } else {
                BOOST_LOG(warning) << "[evdi_grab] Failed to restore compositor tiling";
              }
            }

            if (!armed || !backend) return;

            split->abort_requested.store(true, std::memory_order_release);

            std::thread([backend = this->backend, split = this->split]() {
              auto split_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
              while (split->in_flight.load(std::memory_order_acquire)) {
                if (std::chrono::steady_clock::now() >= split_deadline) {
                  BOOST_LOG(warning) << "[evdi_grab] Isolate thread still running after 45s";
                  break;
                }
                if (stream::session::active_session_count() > 0) {
                  BOOST_LOG(info) << "[evdi_grab] New session started — aborting restore";
                  return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
              }

              if (split->inline_rollback_done.load(std::memory_order_acquire)) {
                clear_restore_layout();
                return;
              }

              bool evdi_clear = backend->wait_evdi_unplugged_for_restore(8000);
              if (stream::session::active_session_count() > 0) {
                BOOST_LOG(info) << "[evdi_grab] New session started during restore wait — aborting";
                return;
              }

              if (evdi_clear) {
                auto leftover = read_restore_layout();
                auto snapshot = read_known_physicals();
                auto restore_targets = merge_restore_targets(leftover, snapshot);
                if (restore_targets.empty()) {
                  clear_restore_layout();
                  return;
                }
                BOOST_LOG(info) << "[evdi_grab] Restoring " << restore_targets.size()
                                << " physical output(s) via " << backend->name();
                if (backend->restore_outputs(restore_targets) &&
                    backend->verify_outputs_enabled(restore_targets, 8000)) {
                  if (stream::session::active_session_count() == 0) {
                    clear_restore_layout();
                  }
                  BOOST_LOG(info) << "[evdi_grab] Output restore complete";
                  return;
                }
                BOOST_LOG(warning) << "[evdi_grab] Output restore failed via " << backend->name();
              }

              if (backend->needs_systemd_restart_fallback()) {
                BOOST_LOG(info) << "[evdi_grab] Falling back to apollo service restart for restore";
                std::system("systemctl --user restart --no-block apollo.service");
              }
            }).detach();
          }
        };

        const bool pending_restore = !read_restore_layout().empty();
        OutputRestoreGuard restore_guard {backend_, pending_restore};
        restore_guard.client_uuid = client_uuid_;
        restore_guard.evdi_output_name = evdi_output_name_;
        restore_guard.width = requested_width_;
        restore_guard.height = requested_height_;

        const auto disable_after = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
        bool disable_check_done = false;
        bool evdi_live = false;
        bool liveness_gave_up = false;
        const auto liveness_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);

        auto next_scale_save = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        auto last_known_scale = std::make_shared<std::atomic<double>>(0.0);
        auto scale_poll_in_flight = std::make_shared<std::atomic<bool>>(false);
        auto scale_apply_done = std::make_shared<std::atomic<bool>>(false);
        auto reinit_after_isolate = std::make_shared<std::atomic<bool>>(false);

        auto next_frame = std::chrono::steady_clock::now();
        sleep_overshoot_logger.reset();

        while (true) {
          if (reinit_after_isolate->load(std::memory_order_acquire)) {
            BOOST_LOG(info) << "[evdi_grab] Reinitializing touch_port after monitor isolation";
            restore_guard.skip_for_reinit = true;
            return capture_e::reinit;
          }

          auto now = std::chrono::steady_clock::now();
          if (next_frame > now) {
            std::this_thread::sleep_for(next_frame - now);
            sleep_overshoot_logger.first_point(next_frame);
            sleep_overshoot_logger.second_point_now_and_log();
          }
          next_frame += delay_;
          if (next_frame < now) {
            next_frame = now + delay_;
          }

          if (disable_check_done && now >= next_scale_save &&
              scale_apply_done->load(std::memory_order_acquire) &&
              !client_uuid_.empty() && !evdi_output_name_.empty() &&
              !scale_poll_in_flight->exchange(true, std::memory_order_acq_rel)) {
            next_scale_save = now + std::chrono::seconds(5);
            std::thread([backend = backend_,
                         uuid = client_uuid_,
                         evdi = evdi_output_name_,
                         w = requested_width_,
                         h = requested_height_,
                         last = last_known_scale,
                         inflight = scale_poll_in_flight]() {
              auto cur = backend->read_output_scale(evdi);
              if (cur && *cur > 0.0 && *cur != last->load(std::memory_order_acquire)) {
                if (nvhttp::update_client_evdi_scale(uuid, w, h, *cur)) {
                  BOOST_LOG(info) << "[evdi_grab] EVDI scale changed to " << *cur
                                  << " — saved for client " << uuid
                                  << " @ " << w << "x" << h;
                  last->store(*cur, std::memory_order_release);
                }
              }
              inflight->store(false, std::memory_order_release);
            }).detach();
          }

          if (!disable_check_done && !liveness_gave_up && !evdi_live &&
              now >= disable_after && now >= liveness_deadline) {
            liveness_gave_up = true;
            disable_check_done = true;
            BOOST_LOG(warning) << "[evdi_grab] Virtual display produced no painted frame within 10s — "
                                  "keeping physical outputs ON (degraded mode)";
          }

          if (!disable_check_done && now >= disable_after && evdi_live) {
            disable_check_done = true;

            const std::string app = proc::proc.get_last_run_app_name();
            const bool is_desktop_session =
              app == "Remote Input" || app == "Desktop" || app == "Low Res Desktop";

            if (backend_->supports_tiling_toggle()) {
              if (is_desktop_session) {
                BOOST_LOG(info) << "[evdi_grab] Keeping tiling enabled for desktop session (app: " << app << ")";
              } else if (backend_->disable_tiling()) {
                BOOST_LOG(info) << "[evdi_grab] Disabled compositor auto-tiling for app: " << app;
                restore_guard.tiling_was_disabled = true;
              }
            }

            if (pending_restore && disabled_outputs_.empty()) {
              scale_apply_done->store(true, std::memory_order_release);
            } else if (disabled_outputs_.empty()) {
              BOOST_LOG(info) << "[evdi_grab] No physical outputs to disable (staying warm for resume)";
              if (!evdi_output_name_.empty() &&
                  !client_uuid_.empty() &&
                  stream::session::active_session_count() <= 1) {
                std::thread([backend = backend_,
                             uuid = client_uuid_,
                             w = requested_width_,
                             h = requested_height_,
                             fps = requested_fps_,
                             evdi = evdi_output_name_,
                             apply_done = scale_apply_done]() {
                  std::this_thread::sleep_for(std::chrono::milliseconds(400));
                  double saved = nvhttp::get_client_evdi_scale(uuid, w, h);
                  double target = (saved > 0.0) ? saved : 1.0;
                  if (backend->apply_mode_and_scale(evdi, w, h, fps, target)) {
                    BOOST_LOG(info) << "[evdi_grab] Applied EVDI mode " << w << "x" << h
                                    << " @ scale " << target << " on " << evdi;
                  }
                  apply_done->store(true, std::memory_order_release);
                }).detach();
              } else {
                scale_apply_done->store(true, std::memory_order_release);
              }
            } else {
              bool list_ok = backend_->is_responsive();
              bool apply_ok = list_ok && backend_->is_apply_responsive();
              if (!list_ok || !apply_ok) {
                BOOST_LOG(warning) << "[evdi_grab] " << backend_->name()
                                   << " unresponsive — leaving physical monitors ON";
                if (!evdi_output_name_.empty()) {
                  backend_->ensure_output_enabled(evdi_output_name_);
                }
                scale_apply_done->store(true, std::memory_order_release);
              } else {
                if (pending_restore) {
                  BOOST_LOG(info) << "[evdi_grab] Preserving pending restore snapshot while isolating outputs";
                } else {
                  persist_restore_layout(disabled_outputs_);
                }
                restore_guard.armed = true;
                restore_guard.split->in_flight.store(true, std::memory_order_release);

                const bool had_offset = (offset_x != 0 || offset_y != 0 ||
                                         env_width != width || env_height != height);
                std::thread([backend = backend_,
                             split = restore_guard.split,
                             targets = disabled_outputs_,
                             evdi = evdi_output_name_,
                             uuid = client_uuid_,
                             w = requested_width_,
                             h = requested_height_,
                             fps = requested_fps_,
                             first_session = (stream::session::active_session_count() <= 1),
                             apply_done = scale_apply_done,
                             reinit_flag = reinit_after_isolate,
                             had_offset,
                             pending_restore]() mutable {
                  struct InFlightGuard {
                    std::shared_ptr<SplitDisableState> s;
                    ~InFlightGuard() {
                      s->in_flight.store(false, std::memory_order_release);
                    }
                  } in_flight_guard {split};

                  double target_scale = 1.0;
                  if (first_session && !uuid.empty()) {
                    double saved = nvhttp::get_client_evdi_scale(uuid, w, h);
                    if (saved > 0.0) target_scale = saved;
                  }

                  bool inline_rb = false;
                  bool ok = backend->isolate_evdi_and_apply(
                    evdi, w, h, fps, target_scale, targets,
                    split->abort_requested, inline_rb
                  );
                  if (inline_rb && !pending_restore) {
                    split->inline_rollback_done.store(true, std::memory_order_release);
                  }
                  apply_done->store(true, std::memory_order_release);
                  if (ok && had_offset && !split->abort_requested.load(std::memory_order_acquire)) {
                    reinit_flag->store(true, std::memory_order_release);
                  }
                }).detach();
              }
            }
          }

          std::shared_ptr<img_t> img_out;
          if (!pull_free_image_cb(img_out)) {
            return capture_e::ok;
          }
          auto *img = static_cast<evdi_img_t *>(img_out.get());

          VDISPLAY::CapturedFrame frame {};
          bool compositor_frame = false;
          int rc;
#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
          if (screencast_) {
            rc = screencast_->capture(frame, img->pixels);
            img->data = img->pixels.data();
            if (rc < 0) {
              if (native_screencast_) {
                if (VDISPLAY::fallBackToEvdi(screencast_)) {
                  BOOST_LOG(warning) << "[evdi_grab] Mutter virtual stream ended; switching topology to EVDI";
                  restore_guard.skip_for_reinit = true;
                  return capture_e::reinit;
                }
                return capture_e::ok;
              }
              BOOST_LOG(warning) << "[evdi_grab] Mutter capture ended; using libevdi";
              screencast_.reset();
              if (!start_evdi_capture()) {
                return capture_e::reinit;
              }
              continue;
            }
            compositor_frame = true;
          } else
#endif
          {
            rc = VDISPLAY::captureFrame(display_name_, &frame);
          }
          if (rc < 0) {
            BOOST_LOG(warning) << "[evdi_grab] captureFrame returned error, requesting reinit";
            return capture_e::reinit;
          }

          if (rc == 1) {
            if (!push_captured_image_cb(std::move(img_out), false)) {
              return capture_e::ok;
            }
            continue;
          }

          if (frame.width != width || frame.height != height || frame.stride != stride_) {
            BOOST_LOG(info) << "[evdi_grab] Reinitializing capture after virtual scanout changed to "
                            << frame.width << "x" << frame.height;
            restore_guard.skip_for_reinit = true;
            return capture_e::reinit;
          }

          if (!evdi_live && frame.data) {
            const size_t span = static_cast<size_t>(frame.stride) * frame.height;
            const size_t step = span > 256 ? span / 256 : 1;
            uint8_t acc = 0;
            for (size_t i = 0; i < span; i += step) {
              acc |= frame.data[i];
            }
            if (compositor_frame || acc != 0) {
              evdi_live = true;
              BOOST_LOG(info) << "[evdi_grab] Virtual display confirmed live (fourcc=0x"
                              << std::hex << frame.pixel_format << std::dec << ")";
            }
          }

          if (img->width != width || img->height != height) {
            img->resize(width, height, stride_);
          }

          if (!compositor_frame) {
            // Convert only when the compositor scans out XBGR/ABGR (memory RGBX).
            // Compositors using XRGB/ARGB (e.g. GNOME Mutter, KWin, Xorg) already
            // produce BGRX in memory matching AV_PIX_FMT_BGR0.
            const bool needs_rb_swap =
              (frame.pixel_format == kDrmFormatXBGR8888 || frame.pixel_format == kDrmFormatABGR8888);
            if (needs_rb_swap) {
              const uint8_t *src = frame.data;
              uint8_t *dst = img->data;
              const size_t pixels = static_cast<size_t>(width) * height;
              for (size_t i = 0; i < pixels; ++i) {
                dst[i * 4 + 0] = src[i * 4 + 2];
                dst[i * 4 + 1] = src[i * 4 + 1];
                dst[i * 4 + 2] = src[i * 4 + 0];
                dst[i * 4 + 3] = src[i * 4 + 3];
              }
            } else {
              std::memcpy(img->data, frame.data, static_cast<size_t>(stride_) * height);
            }

            VDISPLAY::blendCursor(display_name_, img->data, width, height, stride_);
          }
          img->frame_timestamp = std::chrono::steady_clock::now();

          if (!push_captured_image_cb(std::move(img_out), true)) {
            return capture_e::ok;
          }
        }
      }

      std::shared_ptr<img_t> alloc_img() override {
        auto img = std::make_shared<evdi_img_t>();
        img->resize(width, height, stride_);
        return img;
      }

      std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e /*pix_fmt*/) override {
        return std::make_unique<avcodec_encode_device_t>();
      }

      int dummy_img(img_t *img) override {
        if (!img) return -1;
        auto *image = static_cast<evdi_img_t *>(img);
        image->resize(width, height, stride_);
        std::fill(image->pixels.begin(), image->pixels.end(), 0);
        return 0;
      }

      ~evdi_display_t() override {
        if (evdi_buffer_registered_) {
          VDISPLAY::unregisterCaptureBuffer(display_name_);
        }
      }

    private:
      bool start_evdi_capture() {
        evdi_buffer_registered_ = VDISPLAY::registerCaptureBuffer(display_name_);
        if (!evdi_buffer_registered_) {
          BOOST_LOG(error) << "[evdi_grab] Failed to register capture buffer for " << display_name_;
        }
        return evdi_buffer_registered_;
      }

#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
      std::shared_ptr<gnome_screencast_t> screencast_;
      bool native_screencast_ {false};
#endif
      bool evdi_buffer_registered_ {false};
      std::string display_name_;
      std::chrono::nanoseconds delay_;
      int stride_ {0};
      int requested_width_ {0};
      int requested_height_ {0};
      int requested_fps_ {60};
      std::string evdi_output_name_;
      std::vector<OutputLayoutEntry> disabled_outputs_;
      std::string client_uuid_;
      std::shared_ptr<DisplayBackend> backend_;
    };

  }  // namespace

  std::shared_ptr<display_t> evdi_display(mem_type_e /*hwdevice_type*/,
                                          const std::string &display_name,
                                          const video::config_t &config) {
    auto disp = std::make_shared<evdi_display_t>(display_name, config);
    if (!disp->init()) {
      return nullptr;
    }
    return disp;
  }

  std::vector<std::string> evdi_display_names() {
    return VDISPLAY::matchDisplay("");
  }

  void evdi_grab_startup_recovery() {
    auto backend = create_display_backend();

    if (backend->has_pending_tiling_restore()) {
      if (backend->restore_tiling()) {
        BOOST_LOG(info) << "[evdi_grab] startup recovery: restored tiling via " << backend->name();
      } else {
        BOOST_LOG(warning) << "[evdi_grab] startup recovery: failed to restore tiling";
      }
    }

    auto leftover = read_restore_layout();
    if (leftover.empty()) {
      return;
    }
    auto snapshot = read_known_physicals();
    auto restore_targets = merge_restore_targets(leftover, snapshot);
    if (restore_targets.empty()) {
      clear_restore_layout();
      return;
    }

    if (!backend->is_apply_responsive()) {
      BOOST_LOG(warning) << "[evdi_grab] startup recovery: " << backend->name()
                         << " apply unresponsive; preserving restore snapshot";
      return;
    }

    BOOST_LOG(info) << "[evdi_grab] startup recovery: restoring "
                    << restore_targets.size() << " outputs via " << backend->name();
    if (backend->restore_outputs(restore_targets) && backend->verify_outputs_enabled(restore_targets, 8000)) {
      clear_restore_layout();
      BOOST_LOG(info) << "[evdi_grab] startup recovery complete";
    } else {
      BOOST_LOG(warning) << "[evdi_grab] startup recovery failed; preserving restore snapshot";
    }
  }

}  // namespace platf
