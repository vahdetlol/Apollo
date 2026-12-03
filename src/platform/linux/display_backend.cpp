/**
 * @file src/platform/linux/display_backend.cpp
 * @brief Multi-desktop display backend implementations for Linux.
 */

// standard includes
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

// lib includes
#include <nlohmann/json.hpp>
#ifdef SUNSHINE_HAS_GIO
  #include <gio/gio.h>
#endif

// local includes
#include "display_backend.h"
#include "src/logging.h"
#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
  #include "src/utility.h"
  #include "virtual_display.h"
#endif

namespace fs = std::filesystem;
using namespace std::literals;

namespace platf {

  bool is_apollo_evdi_identity(std::string_view vendor,
                               std::string_view product,
                               std::string_view raw_block) {
    if (product.find("APOLLO VDISP") != std::string_view::npos) {
      return true;
    }
    if (product.rfind("APV", 0) == 0 && product.size() >= 12) {
      if (vendor.empty() || vendor == "APL" || vendor == "ARL" || vendor.find("Arlotto") != std::string_view::npos) {
        return true;
      }
    }
    if (!raw_block.empty()) {
      if (raw_block.find("APOLLO VDISP") != std::string_view::npos) {
        return true;
      }
      if (raw_block.find("make=\"Arlotto Comnet Inc\" model=\"APV") != std::string_view::npos) {
        return true;
      }
    }
    return false;
  }

  namespace {

    // =========================================================================
    // Shared utilities
    // =========================================================================

    std::string to_lower(std::string s) {
      for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
      return s;
    }

    std::string shell_quote(std::string_view sv) {
      std::string out;
      out.reserve(sv.size() + 2);
      out.push_back('\'');
      for (char c : sv) {
        if (c == '\'') {
          out += "'\\''";
        } else {
          out.push_back(c);
        }
      }
      out.push_back('\'');
      return out;
    }

    int run_command_capture(const std::string &cmd, std::string &output) {
      output.clear();
      FILE *pipe = ::popen(cmd.c_str(), "r");
      if (!pipe) {
        return -1;
      }
      std::array<char, 4096> chunk {};
      while (auto n = ::fread(chunk.data(), 1, chunk.size(), pipe)) {
        output.append(chunk.data(), n);
      }
      int status = ::pclose(pipe);
      if (status == -1) return -1;
      return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
    }

    int run_command_with_input(const std::string &cmd, std::string_view input) {
      FILE *pipe = ::popen(cmd.c_str(), "w");
      if (!pipe) {
        return -1;
      }
      size_t written = 0;
      while (written < input.size()) {
        size_t n = ::fwrite(input.data() + written, 1, input.size() - written, pipe);
        if (n == 0) break;
        written += n;
      }
      int status = ::pclose(pipe);
      if (status == -1) return -1;
      return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
    }

    bool command_exists(const char *bin) {
      const char *path_env = std::getenv("PATH");
      if (!path_env) return false;
      std::stringstream ss(path_env);
      std::string dir;
      while (std::getline(ss, dir, ':')) {
        if (dir.empty()) continue;
        std::string full = dir + "/" + bin;
        if (::access(full.c_str(), X_OK) == 0) {
          return true;
        }
      }
      return false;
    }

    std::string cache_dir() {
      const char *home = std::getenv("HOME");
      if (!home) return {};
      std::string path = std::string(home) + "/.cache/apollo";
      ::mkdir(path.c_str(), 0700);
      return path;
    }

    std::string read_small_file(const std::string &path) {
      FILE *f = std::fopen(path.c_str(), "r");
      if (!f) return {};
      char buf[64];
      size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
      std::fclose(f);
      if (n == 0) return {};
      buf[n] = '\0';
      return std::string(buf, n);
    }

    bool write_small_file(const std::string &path, std::string_view data) {
      FILE *f = std::fopen(path.c_str(), "w");
      if (!f) return false;
      bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
      std::fclose(f);
      return ok;
    }

    /// Scans /sys/class/drm for connected EVDI connectors (e.g. "DVI-I-1")
    /// and inspects their raw EDID for Apollo signatures. Works across every
    /// Wayland compositor and X11 regardless of whether the DE CLI prints EDIDs.
    std::vector<std::string> sysfs_evdi_connectors() {
      std::vector<std::string> connectors;
      std::error_code ec;
      for (const auto &entry : fs::directory_iterator("/sys/class/drm", ec)) {
        if (ec) break;
        const std::string fname = entry.path().filename().string();
        if (fname.rfind("card", 0) != 0) continue;
        auto dash = fname.find('-');
        if (dash == std::string::npos) continue;

        std::string card_name = fname.substr(0, dash);
        fs::path driver_link = fs::path("/sys/class/drm") / card_name / "device" / "driver";
        std::error_code rl_ec;
        fs::path target = fs::read_symlink(driver_link, rl_ec);
        if (rl_ec || target.filename().string() != "evdi") {
          continue;
        }

        // Check connection status if readable
        std::ifstream status_f(entry.path() / "status");
        std::string status;
        if (status_f && std::getline(status_f, status)) {
          if (status != "connected") continue;
        }

        // Verify EDID contains APOLLO VDISP or APV signature if readable
        std::ifstream edid_f(entry.path() / "edid", std::ios::binary);
        if (edid_f) {
          std::string raw((std::istreambuf_iterator<char>(edid_f)), std::istreambuf_iterator<char>());
          if (!raw.empty() &&
              raw.find("APOLLO VDISP") == std::string::npos &&
              raw.find("APV") == std::string::npos) {
            continue;
          }
        }
        connectors.push_back(fname.substr(dash + 1));
      }
      return connectors;
    }

    bool matches_sysfs_evdi_connector(std::string_view output_name,
                                      const std::vector<std::string> &sysfs_conns) {
      for (const auto &c : sysfs_conns) {
        if (output_name == c) return true;
        // Xorg modesetting often appends a GPU suffix, e.g. DVI-I-1-1
        if (output_name.size() > c.size() &&
            output_name.rfind(c, 0) == 0 &&
            output_name[c.size()] == '-') {
          return true;
        }
      }
      return false;
    }

    void accumulate_extent(int x, int y, int w, int h, int &total_w, int &total_h) {
      if (w > 0 && h > 0) {
        total_w = std::max(total_w, x + w);
        total_h = std::max(total_h, y + h);
      }
    }

    bool default_verify_enabled(DisplayBackend &backend,
                                const std::vector<OutputLayoutEntry> &targets,
                                int timeout_ms) {
      auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
      while (true) {
        CompositorLayout layout {};
        if (backend.query_layout(layout)) {
          bool all_enabled = true;
          for (const auto &t : targets) {
            bool found = false;
            for (const auto &e : layout.other_enabled_outputs) {
              if (e.name == t.name) {
                found = true;
                break;
              }
            }
            if (!found) {
              all_enabled = false;
              break;
            }
          }
          if (all_enabled) return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
          return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
      }
    }

    // =========================================================================
    // 1. GNOME Mutter Backend (org.gnome.Mutter.DisplayConfig via GIO D-Bus)
    // =========================================================================
#ifdef SUNSHINE_HAS_GIO
    class GnomeMutterBackend final : public DisplayBackend {
    public:
      std::string name() const override {
        return "gnome-mutter";
      }

      struct MutterMode {
        std::string id;
        int width {0};
        int height {0};
        double refresh_hz {60.0};
        double preferred_scale {1.0};
        std::vector<double> supported_scales;
        bool is_current {false};
        bool is_preferred {false};
      };

      struct MutterMonitor {
        std::string connector;
        std::string vendor;
        std::string product;
        std::string serial;
        std::vector<MutterMode> modes;
      };

      struct MutterLogical {
        int x {0};
        int y {0};
        double scale {1.0};
        uint32_t transform {0};
        bool primary {false};
        std::vector<std::string> connectors;
      };

      struct MutterState {
        uint32_t serial {0};
        bool supports_changing_layout_mode {false};
        uint32_t layout_mode {1};
        std::vector<MutterMonitor> monitors;
        std::vector<MutterLogical> logicals;
      };

      static bool fetch_state(MutterState &out) {
        GError *err = nullptr;
        GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
        if (!bus) {
          if (err) {
            BOOST_LOG(debug) << "[gnome-mutter] session bus unavailable: " << err->message;
            g_error_free(err);
          }
          return false;
        }
        std::unique_ptr<GDBusConnection, decltype(&g_object_unref)> bus_guard(bus, g_object_unref);

        GVariant *res = g_dbus_connection_call_sync(
          bus,
          "org.gnome.Mutter.DisplayConfig",
          "/org/gnome/Mutter/DisplayConfig",
          "org.gnome.Mutter.DisplayConfig",
          "GetCurrentState",
          nullptr,
          G_VARIANT_TYPE("(ua((ssss)a(siiddada{sv})a{sv})a(iiduba(ssss)a{sv})a{sv})"),
          G_DBUS_CALL_FLAGS_NONE,
          3000,
          nullptr,
          &err
        );
        if (!res) {
          if (err) {
            BOOST_LOG(debug) << "[gnome-mutter] GetCurrentState failed: " << err->message;
            g_error_free(err);
          }
          return false;
        }
        std::unique_ptr<GVariant, decltype(&g_variant_unref)> res_guard(res, g_variant_unref);

        g_variant_get_child(res, 0, "u", &out.serial);

        // Parse monitors: a((ssss)a(siiddada{sv})a{sv})
        GVariant *monitors_var = g_variant_get_child_value(res, 1);
        std::unique_ptr<GVariant, decltype(&g_variant_unref)> mons_guard(monitors_var, g_variant_unref);
        GVariantIter mon_iter;
        g_variant_iter_init(&mon_iter, monitors_var);
        while (GVariant *mon_elem = g_variant_iter_next_value(&mon_iter)) {
          std::unique_ptr<GVariant, decltype(&g_variant_unref)> elem_guard(mon_elem, g_variant_unref);
          MutterMonitor mon;

          GVariant *id_var = g_variant_get_child_value(mon_elem, 0);
          std::unique_ptr<GVariant, decltype(&g_variant_unref)> id_guard(id_var, g_variant_unref);
          const char *c = nullptr, *v = nullptr, *p = nullptr, *s = nullptr;
          g_variant_get(id_var, "(&s&s&s&s)", &c, &v, &p, &s);
          mon.connector = c ? c : "";
          mon.vendor = v ? v : "";
          mon.product = p ? p : "";
          mon.serial = s ? s : "";

          GVariant *modes_var = g_variant_get_child_value(mon_elem, 1);
          std::unique_ptr<GVariant, decltype(&g_variant_unref)> modes_guard(modes_var, g_variant_unref);
          GVariantIter mode_iter;
          g_variant_iter_init(&mode_iter, modes_var);
          while (GVariant *mode_elem = g_variant_iter_next_value(&mode_iter)) {
            std::unique_ptr<GVariant, decltype(&g_variant_unref)> me_guard(mode_elem, g_variant_unref);
            MutterMode mode;
            const char *mid = nullptr;
            gint32 mw = 0, mh = 0;
            gdouble mref = 60.0, pref_scale = 1.0;
            GVariant *scales_var = nullptr;
            GVariant *mprops_var = nullptr;
            g_variant_get(mode_elem, "(&siidd@ad@a{sv})",
                          &mid, &mw, &mh, &mref, &pref_scale, &scales_var, &mprops_var);
            std::unique_ptr<GVariant, decltype(&g_variant_unref)> sc_guard(scales_var, g_variant_unref);
            std::unique_ptr<GVariant, decltype(&g_variant_unref)> mp_guard(mprops_var, g_variant_unref);

            mode.id = mid ? mid : "";
            mode.width = mw;
            mode.height = mh;
            mode.refresh_hz = mref;
            mode.preferred_scale = pref_scale;

            if (scales_var) {
              GVariantIter sc_iter;
              g_variant_iter_init(&sc_iter, scales_var);
              gdouble sv = 1.0;
              while (g_variant_iter_loop(&sc_iter, "d", &sv)) {
                mode.supported_scales.push_back(sv);
              }
            }
            if (mprops_var) {
              gboolean cur = FALSE, pref = FALSE;
              if (g_variant_lookup(mprops_var, "is-current", "b", &cur)) mode.is_current = (cur != FALSE);
              if (g_variant_lookup(mprops_var, "is-preferred", "b", &pref)) mode.is_preferred = (pref != FALSE);
            }
            mon.modes.push_back(std::move(mode));
          }
          out.monitors.push_back(std::move(mon));
        }

        // Parse logical_monitors: a(iiduba(ssss)a{sv})
        GVariant *logicals_var = g_variant_get_child_value(res, 2);
        std::unique_ptr<GVariant, decltype(&g_variant_unref)> logs_guard(logicals_var, g_variant_unref);
        GVariantIter log_iter;
        g_variant_iter_init(&log_iter, logicals_var);
        while (GVariant *log_elem = g_variant_iter_next_value(&log_iter)) {
          std::unique_ptr<GVariant, decltype(&g_variant_unref)> le_guard(log_elem, g_variant_unref);
          MutterLogical lm;
          gint32 lx = 0, ly = 0;
          gdouble lscale = 1.0;
          guint32 ltransform = 0;
          gboolean lprimary = FALSE;
          GVariant *lids_var = nullptr;
          GVariant *lprops_var = nullptr;
          g_variant_get(log_elem, "(iidub@a(ssss)@a{sv})",
                        &lx, &ly, &lscale, &ltransform, &lprimary, &lids_var, &lprops_var);
          std::unique_ptr<GVariant, decltype(&g_variant_unref)> li_guard(lids_var, g_variant_unref);
          std::unique_ptr<GVariant, decltype(&g_variant_unref)> lp_guard(lprops_var, g_variant_unref);

          lm.x = lx;
          lm.y = ly;
          lm.scale = lscale;
          lm.transform = ltransform;
          lm.primary = (lprimary != FALSE);

          if (lids_var) {
            GVariantIter lid_iter;
            g_variant_iter_init(&lid_iter, lids_var);
            const char *c = nullptr, *v = nullptr, *p = nullptr, *s = nullptr;
            while (g_variant_iter_loop(&lid_iter, "(&s&s&s&s)", &c, &v, &p, &s)) {
              if (c) lm.connectors.emplace_back(c);
            }
          }
          out.logicals.push_back(std::move(lm));
        }

        // Parse global properties
        GVariant *props_var = g_variant_get_child_value(res, 3);
        std::unique_ptr<GVariant, decltype(&g_variant_unref)> props_guard(props_var, g_variant_unref);
        gboolean can_change = FALSE;
        guint32 lm_mode = 1;
        if (g_variant_lookup(props_var, "supports-changing-layout-mode", "b", &can_change)) {
          out.supports_changing_layout_mode = (can_change != FALSE);
        }
        if (g_variant_lookup(props_var, "layout-mode", "u", &lm_mode)) {
          out.layout_mode = lm_mode;
        }
        return true;
      }

      static const MutterMode *pick_mode(const MutterMonitor &mon, int target_w, int target_h, int target_hz) {
        const MutterMode *best = nullptr;
        double best_score = 1e18;
        for (const auto &m : mon.modes) {
          double score = 0.0;
          if (target_w > 0 && target_h > 0) {
            if (m.width == target_w && m.height == target_h) {
              score = (target_hz > 0) ? std::abs(m.refresh_hz - target_hz) : (m.is_preferred ? 0.0 : 1.0);
            } else {
              score = 1e6 + std::abs(m.width - target_w) * 10.0 + std::abs(m.height - target_h) * 10.0;
            }
          } else if (m.is_current) {
            return &m;
          } else if (m.is_preferred) {
            score = 0.0;
          } else {
            score = 100.0;
          }
          if (!best || score < best_score) {
            best = &m;
            best_score = score;
          }
        }
        return best;
      }

      static double snap_scale(const MutterMode *mode, double desired) {
        if (desired <= 0.0) desired = 1.0;
        if (!mode || mode->supported_scales.empty()) return desired;
        double best = mode->supported_scales[0];
        double best_diff = std::abs(best - desired);
        for (double s : mode->supported_scales) {
          double d = std::abs(s - desired);
          if (d < best_diff) {
            best = s;
            best_diff = d;
          }
        }
        return best;
      }

      struct ApplyLogicalItem {
        int x {0};
        int y {0};
        double scale {1.0};
        uint32_t transform {0};
        bool primary {false};
        std::vector<std::pair<std::string, std::string>> connector_modes;  ///< (connector, mode_id)
      };

      static bool apply_monitors_config(uint32_t serial,
                                        bool supports_layout_mode,
                                        const std::vector<ApplyLogicalItem> &items) {
        if (items.empty()) return false;
        GError *err = nullptr;
        GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
        if (!bus) {
          if (err) {
            BOOST_LOG(warning) << "[gnome-mutter] session bus error: " << err->message;
            g_error_free(err);
          }
          return false;
        }
        std::unique_ptr<GDBusConnection, decltype(&g_object_unref)> bus_guard(bus, g_object_unref);

        GVariantBuilder logical_builder;
        g_variant_builder_init(&logical_builder, G_VARIANT_TYPE("a(iiduba(ssa{sv}))"));
        for (const auto &item : items) {
          if (item.connector_modes.empty()) continue;
          GVariantBuilder mons_builder;
          g_variant_builder_init(&mons_builder, G_VARIANT_TYPE("a(ssa{sv})"));
          for (const auto &[conn, mid] : item.connector_modes) {
            GVariantBuilder mon_props;
            g_variant_builder_init(&mon_props, G_VARIANT_TYPE("a{sv}"));
            g_variant_builder_add(&mons_builder, "(ss@a{sv})",
                                  conn.c_str(),
                                  mid.c_str(),
                                  g_variant_builder_end(&mon_props));
          }
          g_variant_builder_add(&logical_builder, "(iidub@a(ssa{sv}))",
                                static_cast<gint32>(item.x),
                                static_cast<gint32>(item.y),
                                static_cast<gdouble>(item.scale),
                                static_cast<guint32>(item.transform),
                                item.primary ? TRUE : FALSE,
                                g_variant_builder_end(&mons_builder));
        }

        GVariantBuilder props_builder;
        g_variant_builder_init(&props_builder, G_VARIANT_TYPE("a{sv}"));
        if (supports_layout_mode) {
          // Logical layout mode (1) is required for fractional scaling and clean coordinates.
          g_variant_builder_add(&props_builder, "{sv}", "layout-mode", g_variant_new_uint32(1));
        }

        // Method = 1 (temporary): applies immediately without user confirmation popup
        // and without modifying ~/.config/monitors.xml.
        GVariant *params = g_variant_new("(uu@a(iiduba(ssa{sv}))@a{sv})",
                                         static_cast<guint32>(serial),
                                         static_cast<guint32>(1),
                                         g_variant_builder_end(&logical_builder),
                                         g_variant_builder_end(&props_builder));

        GVariant *reply = g_dbus_connection_call_sync(
          bus,
          "org.gnome.Mutter.DisplayConfig",
          "/org/gnome/Mutter/DisplayConfig",
          "org.gnome.Mutter.DisplayConfig",
          "ApplyMonitorsConfig",
          params,
          nullptr,
          G_DBUS_CALL_FLAGS_NONE,
          10000,
          nullptr,
          &err
        );
        if (!reply) {
          if (err) {
            BOOST_LOG(warning) << "[gnome-mutter] ApplyMonitorsConfig failed: " << err->message;
            g_error_free(err);
          }
          return false;
        }
        g_variant_unref(reply);
        return true;
      }

#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
      static bool has_active_nvidia_scanout() {
        const fs::path drm_class = "/sys/class/drm";
        std::error_code error;
        for (const auto &entry : fs::directory_iterator(drm_class, error)) {
          const auto name = entry.path().filename().string();
          const auto separator = name.find('-');
          if (!name.starts_with("card") || separator == std::string::npos) {
            continue;
          }
          std::string enabled, dpms, status;
          std::ifstream(entry.path() / "enabled") >> enabled;
          std::ifstream(entry.path() / "dpms") >> dpms;
          std::ifstream(entry.path() / "status") >> status;
          if (enabled != "enabled" || dpms != "On" || status != "connected") {
            continue;
          }
          const auto driver = fs::read_symlink(drm_class / name.substr(0, separator) / "device" / "driver", error);
          if (!error && driver.filename() == "nvidia") {
            return true;
          }
        }
        return false;
      }

      static void clear_stale_nvidia_scanout(const std::string &virtual_output,
                                            const std::atomic<bool> &abort_requested) {
        if (abort_requested.load(std::memory_order_acquire) || !has_active_nvidia_scanout()) {
          return;
        }
        MutterState state;
        if (!fetch_state(state) || state.logicals.size() != 1) {
          return;
        }
        const auto &connectors = state.logicals.front().connectors;
        if (connectors.size() != 1 || connectors.front() != virtual_output) {
          return;
        }

        constexpr auto service = "org.gnome.Mutter.DisplayConfig";
        constexpr auto path = "/org/gnome/Mutter/DisplayConfig";
        constexpr auto properties = "org.freedesktop.DBus.Properties";
        constexpr auto power = "PowerSaveMode";
        constexpr gint32 on = 0;
        constexpr gint32 off = 3;
        std::unique_ptr<GDBusConnection, decltype(&g_object_unref)> bus(
          g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr), g_object_unref);
        if (!bus) {
          return;
        }

        using variant_ptr = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
        variant_ptr reply(g_dbus_connection_call_sync(
          bus.get(), service, path, properties, "Get", g_variant_new("(ss)", service, power),
          G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, nullptr), g_variant_unref);
        if (!reply) {
          return;
        }
        GVariant *value = nullptr;
        g_variant_get(reply.get(), "(v)", &value);
        variant_ptr current(value, g_variant_unref);
        if (!g_variant_is_of_type(current.get(), G_VARIANT_TYPE_INT32) ||
            g_variant_get_int32(current.get()) != on || abort_requested.load(std::memory_order_acquire)) {
          return;
        }

        const auto set_power = [&](gint32 mode) {
          variant_ptr result(g_dbus_connection_call_sync(
            bus.get(), service, path, properties, "Set",
            g_variant_new("(ssv)", service, power, g_variant_new_int32(mode)),
            G_VARIANT_TYPE_UNIT, G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, nullptr), g_variant_unref);
          return static_cast<bool>(result);
        };

        // A native virtual output has no KMS scanout. Explicitly stop any
        // lingering physical scanout, then return Mutter to its previous mode.
        if (set_power(off)) {
          const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
          while (std::chrono::steady_clock::now() < deadline &&
                 !abort_requested.load(std::memory_order_acquire) && has_active_nvidia_scanout()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
          }
        }
        // A timed-out D-Bus call can still have changed the property.
        if (!set_power(on) && !set_power(on)) {
          BOOST_LOG(warning) << "[gnome-mutter] Could not reset PowerSaveMode after NVIDIA scanout cleanup";
        } else if (has_active_nvidia_scanout()) {
          BOOST_LOG(warning) << "[gnome-mutter] NVIDIA physical scanout remained active after virtual isolation";
        } else {
          BOOST_LOG(info) << "[gnome-mutter] Disabled stale NVIDIA physical scanout";
        }
      }
#endif

      static std::vector<ApplyLogicalItem> build_items_from_state(const MutterState &state,
                                                                  const std::string &override_conn = {},
                                                                  const std::string &override_mode = {},
                                                                  double override_scale = -1.0) {
        std::vector<ApplyLogicalItem> items;
        for (const auto &lm : state.logicals) {
          ApplyLogicalItem item;
          item.x = lm.x;
          item.y = lm.y;
          item.scale = lm.scale;
          item.transform = lm.transform;
          item.primary = lm.primary;
          for (const auto &conn : lm.connectors) {
            const MutterMonitor *mon = nullptr;
            for (const auto &m : state.monitors) {
              if (m.connector == conn) {
                mon = &m;
                break;
              }
            }
            if (!mon) continue;
            const MutterMode *cur_mode = pick_mode(*mon, 0, 0, 0);
            std::string mode_id = cur_mode ? cur_mode->id : "";
            if (conn == override_conn) {
              if (!override_mode.empty()) mode_id = override_mode;
              if (override_scale > 0.0) item.scale = override_scale;
            }
            if (!mode_id.empty()) {
              item.connector_modes.emplace_back(conn, mode_id);
            }
          }
          if (!item.connector_modes.empty()) {
            items.push_back(std::move(item));
          }
        }
        return items;
      }

      bool query_layout(CompositorLayout &out) override {
        MutterState state;
        if (!fetch_state(state)) return false;

        const auto sysfs_conns = sysfs_evdi_connectors();
#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
        const auto virtual_connector = VDISPLAY::gnomeVirtualConnector();
#endif
        out = {};
        bool found_evdi = false;

        for (const auto &mon : state.monitors) {
          const MutterLogical *lm_match = nullptr;
          for (const auto &lm : state.logicals) {
            for (const auto &c : lm.connectors) {
              if (c == mon.connector) {
                lm_match = &lm;
                break;
              }
            }
            if (lm_match) break;
          }

          const MutterMode *cur_mode = nullptr;
          for (const auto &m : mon.modes) {
            if (m.is_current) {
              cur_mode = &m;
              break;
            }
          }

          OutputLayoutEntry entry;
          entry.name = mon.connector;
          entry.vendor = mon.vendor;
          entry.product = mon.product;
          entry.serial = mon.serial;
          entry.is_evdi = is_apollo_evdi_identity(mon.vendor, mon.product) ||
                          matches_sysfs_evdi_connector(mon.connector, sysfs_conns);
#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
          if (!virtual_connector.empty()) {
            entry.is_evdi = mon.connector == virtual_connector;
          }
#endif
          entry.enabled = (lm_match != nullptr);
          if (lm_match) {
            entry.x = lm_match->x;
            entry.y = lm_match->y;
            entry.scale = lm_match->scale;
            entry.transform = lm_match->transform;
            entry.primary = lm_match->primary;
          }
          if (cur_mode) {
            entry.mode_id = cur_mode->id;
            entry.width = cur_mode->width;
            entry.height = cur_mode->height;
            entry.refresh_mhz = static_cast<int>(std::llround(cur_mode->refresh_hz * 1000.0));
          }

          if (entry.enabled) {
            int eff_w = entry.width;
            int eff_h = entry.height;
            if (entry.transform == 1 || entry.transform == 3 ||
                entry.transform == 5 || entry.transform == 7) {
              std::swap(eff_w, eff_h);
            }
            accumulate_extent(entry.x, entry.y, eff_w, eff_h, out.total_width, out.total_height);
          }

          if (entry.is_evdi) {
            if (!found_evdi) {
              out.evdi_output_name = entry.name;
              out.evdi_enabled = entry.enabled;
              out.evdi_offset_x = entry.x;
              out.evdi_offset_y = entry.y;
              out.evdi_current_width = entry.width;
              out.evdi_current_height = entry.height;
              out.evdi_scale = entry.scale > 0.0 ? entry.scale : 1.0;
              found_evdi = true;
            }
          } else if (entry.enabled) {
            out.other_enabled_outputs.push_back(std::move(entry));
          } else {
            out.other_disabled_outputs.push_back(std::move(entry));
          }
        }

        return found_evdi;
      }

      std::optional<double> read_output_scale(const std::string &output_name) override {
        MutterState state;
        if (!fetch_state(state)) return std::nullopt;
        for (const auto &lm : state.logicals) {
          for (const auto &c : lm.connectors) {
            if (c == output_name) {
              return lm.scale;
            }
          }
        }
        return std::nullopt;
      }

      bool is_responsive(int /*timeout_ms*/) override {
        MutterState state;
        return fetch_state(state);
      }

      bool is_apply_responsive(int /*timeout_ms*/) override {
        GError *err = nullptr;
        GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
        if (!bus) {
          if (err) g_error_free(err);
          return false;
        }
        std::unique_ptr<GDBusConnection, decltype(&g_object_unref)> bus_guard(bus, g_object_unref);
        GVariant *reply = g_dbus_connection_call_sync(
          bus,
          "org.gnome.Mutter.DisplayConfig",
          "/org/gnome/Mutter/DisplayConfig",
          "org.freedesktop.DBus.Properties",
          "Get",
          g_variant_new("(ss)", "org.gnome.Mutter.DisplayConfig", "ApplyMonitorsConfigAllowed"),
          G_VARIANT_TYPE("(v)"),
          G_DBUS_CALL_FLAGS_NONE,
          1500,
          nullptr,
          &err
        );
        if (!reply) {
          if (err) g_error_free(err);
          return false;
        }
        std::unique_ptr<GVariant, decltype(&g_variant_unref)> rep_guard(reply, g_variant_unref);
        GVariant *inner = nullptr;
        g_variant_get(reply, "(v)", &inner);
        if (!inner) return true;
        std::unique_ptr<GVariant, decltype(&g_variant_unref)> in_guard(inner, g_variant_unref);
        return g_variant_get_boolean(inner) != FALSE;
      }

      bool ensure_output_enabled(const std::string &output_name) override {
        MutterState state;
        if (!fetch_state(state)) return false;

        for (const auto &lm : state.logicals) {
          for (const auto &c : lm.connectors) {
            if (c == output_name) {
              return true;
            }
          }
        }

        const MutterMonitor *evdi_mon = nullptr;
        for (const auto &m : state.monitors) {
          if (m.connector == output_name) {
            evdi_mon = &m;
            break;
          }
        }
        if (!evdi_mon) return false;
        const MutterMode *mode = pick_mode(*evdi_mon, 0, 0, 0);
        if (!mode) return false;

        int next_x = 0;
        for (const auto &lm : state.logicals) {
          for (const auto &c : lm.connectors) {
            for (const auto &m : state.monitors) {
              if (m.connector != c) continue;
              const MutterMode *cm = pick_mode(m, 0, 0, 0);
              if (cm) {
                int w = cm->width;
                if (state.layout_mode == 1 && lm.scale > 0.0) {
                  w = static_cast<int>(std::llround(w / lm.scale));
                }
                next_x = std::max(next_x, lm.x + w);
              }
            }
          }
        }

        auto items = build_items_from_state(state);
        ApplyLogicalItem evdi_item;
        evdi_item.x = next_x;
        evdi_item.y = 0;
        evdi_item.scale = snap_scale(mode, 1.0);
        evdi_item.transform = 0;
        evdi_item.primary = items.empty();
        evdi_item.connector_modes.emplace_back(output_name, mode->id);
        items.push_back(std::move(evdi_item));

        return apply_monitors_config(state.serial, state.supports_changing_layout_mode, items);
      }

      bool apply_mode_and_scale(const std::string &output_name,
                                int width,
                                int height,
                                int refresh_hz,
                                double scale) override {
        MutterState state;
        if (!fetch_state(state)) return false;

        const MutterMonitor *target_mon = nullptr;
        for (const auto &m : state.monitors) {
          if (m.connector == output_name) {
            target_mon = &m;
            break;
          }
        }
        if (!target_mon) return false;

        const MutterMode *mode = pick_mode(*target_mon, width, height, refresh_hz);
        if (!mode) return false;
        double snapped = snap_scale(mode, scale);

        auto items = build_items_from_state(state, output_name, mode->id, snapped);
        if (items.empty()) return false;
        return apply_monitors_config(state.serial, state.supports_changing_layout_mode, items);
      }

      bool isolate_evdi_and_apply(const std::string &evdi_name,
                                  int width,
                                  int height,
                                  int refresh_hz,
                                  double scale,
                                  const std::vector<OutputLayoutEntry> & /*physicals_to_disable*/,
                                  const std::atomic<bool> &abort_requested,
                                  bool &inline_rollback_done) override {
        inline_rollback_done = false;
        if (abort_requested.load(std::memory_order_acquire)) {
          return false;
        }

        MutterState state;
        if (!fetch_state(state)) return false;

        const MutterMonitor *evdi_mon = nullptr;
        for (const auto &m : state.monitors) {
          if (m.connector == evdi_name) {
            evdi_mon = &m;
            break;
          }
        }
        if (!evdi_mon) return false;

        const MutterMode *mode = pick_mode(*evdi_mon, width, height, refresh_hz);
        if (!mode) return false;
        double snapped = snap_scale(mode, scale);

        ApplyLogicalItem only_evdi;
        only_evdi.x = 0;
        only_evdi.y = 0;
        only_evdi.scale = snapped;
        only_evdi.transform = 0;
        only_evdi.primary = true;
        only_evdi.connector_modes.emplace_back(evdi_name, mode->id);

        if (!apply_monitors_config(state.serial, state.supports_changing_layout_mode, {only_evdi})) {
          return false;
        }
#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
        if (evdi_name == VDISPLAY::gnomeVirtualConnector()) {
          clear_stale_nvidia_scanout(evdi_name, abort_requested);
        }
#endif
        return true;
      }

      bool wait_evdi_unplugged_for_restore(int timeout_ms) override {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        const auto sysfs_conns = sysfs_evdi_connectors();
        while (std::chrono::steady_clock::now() < deadline) {
          MutterState state;
          if (fetch_state(state)) {
            bool evdi_present = false;
            for (const auto &m : state.monitors) {
              if (is_apollo_evdi_identity(m.vendor, m.product) ||
                  matches_sysfs_evdi_connector(m.connector, sysfs_conns)) {
                evdi_present = true;
                break;
              }
            }
            if (!evdi_present) return true;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        // In Mutter, ApplyMonitorsConfig can omit EVDI even if still attached;
        // proceeding with only physical outputs disables EVDI and restores monitors.
        return true;
      }

      bool restore_outputs(const std::vector<OutputLayoutEntry> &targets) override {
        MutterState state;
        if (!fetch_state(state)) return false;

        std::vector<ApplyLogicalItem> items;
        bool has_primary = false;

        for (const auto &t : targets) {
          const MutterMonitor *mon = nullptr;
          for (const auto &m : state.monitors) {
            if (m.connector == t.name) {
              mon = &m;
              break;
            }
          }
          if (!mon) {
            BOOST_LOG(warning) << "[gnome-mutter] Saved monitor " << t.name << " no longer connected; skipping";
            continue;
          }

          const MutterMode *mode = nullptr;
          if (!t.mode_id.empty()) {
            for (const auto &m : mon->modes) {
              if (m.id == t.mode_id) {
                mode = &m;
                break;
              }
            }
          }
          if (!mode) {
            int hz = t.refresh_mhz > 0 ? static_cast<int>(std::llround(t.refresh_mhz / 1000.0)) : 0;
            mode = pick_mode(*mon, t.width, t.height, hz);
          }
          if (!mode) continue;

          ApplyLogicalItem item;
          item.x = t.x;
          item.y = t.y;
          item.scale = snap_scale(mode, t.scale > 0.0 ? t.scale : 1.0);
          item.transform = t.transform;
          item.primary = t.primary;
          if (item.primary) has_primary = true;
          item.connector_modes.emplace_back(mon->connector, mode->id);
          items.push_back(std::move(item));
        }

        if (items.empty()) {
          // Fallback: enable all non-EVDI physical monitors at preferred modes.
          int next_x = 0;
          const auto sysfs_conns = sysfs_evdi_connectors();
          for (const auto &m : state.monitors) {
            if (is_apollo_evdi_identity(m.vendor, m.product) ||
                matches_sysfs_evdi_connector(m.connector, sysfs_conns)) {
              continue;
            }
            const MutterMode *mode = pick_mode(m, 0, 0, 0);
            if (!mode) continue;
            ApplyLogicalItem item;
            item.x = next_x;
            item.y = 0;
            item.scale = snap_scale(mode, 1.0);
            item.transform = 0;
            item.primary = items.empty();
            item.connector_modes.emplace_back(m.connector, mode->id);
            items.push_back(std::move(item));
            next_x += mode->width;
          }
          has_primary = !items.empty();
        }

        if (items.empty()) return false;
        if (!has_primary) {
          items.front().primary = true;
        }
        return apply_monitors_config(state.serial, state.supports_changing_layout_mode, items);
      }

      bool verify_outputs_enabled(const std::vector<OutputLayoutEntry> &targets, int timeout_ms) override {
        // The EVDI connector may already have disappeared, so verify against
        // Mutter's logical monitors directly.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        do {
          MutterState state;
          if (fetch_state(state) && std::all_of(targets.begin(), targets.end(), [&](const auto &target) {
                return std::any_of(state.logicals.begin(), state.logicals.end(), [&](const auto &logical) {
                  return std::find(logical.connectors.begin(), logical.connectors.end(), target.name) != logical.connectors.end();
                });
              })) {
            return true;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(200));
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
      }

      bool supports_tiling_toggle() const override {
        GSettingsSchemaSource *src = g_settings_schema_source_get_default();
        if (!src) return false;
        return g_settings_schema_source_lookup(src, "org.gnome.shell.extensions.forge", TRUE) != nullptr ||
               g_settings_schema_source_lookup(src, "org.gnome.shell.extensions.pop-shell", TRUE) != nullptr;
      }

      bool disable_tiling() override {
        if (!supports_tiling_toggle()) return false;
        auto dir = cache_dir();
        if (dir.empty()) return false;
        std::string state_path = dir + "/prev-gnome-tiling.json";

        nlohmann::json saved = nlohmann::json::object();
        if (::access(state_path.c_str(), F_OK) == 0) {
          return true;
        }

        auto handle_schema = [&](const char *schema_id, const char *key) {
          GSettingsSchemaSource *src = g_settings_schema_source_get_default();
          GSettingsSchema *schema = src ? g_settings_schema_source_lookup(src, schema_id, TRUE) : nullptr;
          if (!schema) return;
          if (g_settings_schema_has_key(schema, key)) {
            GSettings *gs = g_settings_new(schema_id);
            gboolean cur = g_settings_get_boolean(gs, key);
            saved[std::string(schema_id) + ":" + key] = (cur != FALSE);
            if (cur) {
              g_settings_set_boolean(gs, key, FALSE);
            }
            g_object_unref(gs);
          }
          g_settings_schema_unref(schema);
        };

        handle_schema("org.gnome.shell.extensions.forge", "tiling-mode-enabled");
        handle_schema("org.gnome.shell.extensions.pop-shell", "tile-by-default");

        if (saved.empty()) return false;
        g_settings_sync();
        return write_small_file(state_path, saved.dump());
      }

      bool restore_tiling() override {
        auto dir = cache_dir();
        if (dir.empty()) return false;
        std::string state_path = dir + "/prev-gnome-tiling.json";
        std::ifstream f(state_path);
        if (!f) return true;

        nlohmann::json saved;
        try {
          f >> saved;
        } catch (...) {
          std::remove(state_path.c_str());
          return false;
        }

        GSettingsSchemaSource *src = g_settings_schema_source_get_default();
        for (auto it = saved.begin(); it != saved.end(); ++it) {
          auto colon = it.key().find(':');
          if (colon == std::string::npos || !it.value().is_boolean()) continue;
          std::string schema_id = it.key().substr(0, colon);
          std::string key = it.key().substr(colon + 1);
          GSettingsSchema *schema = src ? g_settings_schema_source_lookup(src, schema_id.c_str(), TRUE) : nullptr;
          if (!schema) continue;
          if (g_settings_schema_has_key(schema, key.c_str())) {
            GSettings *gs = g_settings_new(schema_id.c_str());
            g_settings_set_boolean(gs, key.c_str(), it.value().get<bool>() ? TRUE : FALSE);
            g_object_unref(gs);
          }
          g_settings_schema_unref(schema);
        }
        g_settings_sync();
        std::remove(state_path.c_str());
        return true;
      }

      bool has_pending_tiling_restore() const override {
        auto dir = cache_dir();
        if (dir.empty()) return false;
        return ::access((dir + "/prev-gnome-tiling.json").c_str(), F_OK) == 0;
      }
    };
#endif

    // =========================================================================
    // 2. COSMIC Backend (cosmic-randr + CosmicComp autotile files)
    // =========================================================================
    class CosmicBackend final : public DisplayBackend {
    public:
      std::string name() const override {
        return "cosmic";
      }

      static bool parse_position_line(const std::string &block, int &x, int &y) {
        size_t p = block.find("position ");
        if (p == std::string::npos) return false;
        p += sizeof("position ") - 1;
        char *end = nullptr;
        long lx = std::strtol(block.c_str() + p, &end, 10);
        if (!end || end == block.c_str() + p) return false;
        long ly = std::strtol(end, &end, 10);
        x = static_cast<int>(lx);
        y = static_cast<int>(ly);
        return true;
      }

      static bool parse_current_mode(const std::string &block, int &w, int &h, int &refresh_mhz) {
        size_t p = 0;
        while (p < block.size()) {
          size_t mode_pos = block.find("mode ", p);
          if (mode_pos == std::string::npos) return false;
          size_t eol = block.find('\n', mode_pos);
          std::string line = block.substr(mode_pos, eol - mode_pos);
          if (line.find("current=#true") != std::string::npos) {
            int pw = 0, ph = 0, pr = 0;
            if (std::sscanf(line.c_str(), "mode %d %d %d", &pw, &ph, &pr) >= 2) {
              w = pw;
              h = ph;
              refresh_mhz = pr;
              return true;
            }
          }
          p = (eol == std::string::npos) ? block.size() : eol;
        }
        return false;
      }

      static std::optional<double> parse_scale_in_block(std::string_view block) {
        size_t pos = 0;
        while (pos < block.size()) {
          size_t line_end = block.find('\n', pos);
          std::string_view line = (line_end == std::string_view::npos)
                                    ? block.substr(pos)
                                    : block.substr(pos, line_end - pos);
          size_t first = line.find_first_not_of(" \t\r");
          if (first != std::string_view::npos) {
            line.remove_prefix(first);
            if (line.rfind("scale ", 0) == 0) {
              std::string num_str(line.substr(6));
              char *end = nullptr;
              double val = std::strtod(num_str.c_str(), &end);
              if (end && end != num_str.c_str() && val > 0.0) {
                return val;
              }
            }
          }
          if (line_end == std::string_view::npos) break;
          pos = line_end + 1;
        }
        return std::nullopt;
      }

      static std::string read_kdl() {
        std::string buf;
        if (run_command_capture("timeout 3 cosmic-randr list --kdl 2>/dev/null", buf) != 0) {
          return {};
        }
        return buf;
      }

      bool query_layout(CompositorLayout &out) override {
        std::string buf = read_kdl();
        if (buf.empty()) return false;

        out = {};
        bool found_evdi = false;
        const auto sysfs_conns = sysfs_evdi_connectors();
        size_t pos = 0;

        while (pos < buf.size()) {
          size_t output_pos = buf.find("output \"", pos);
          if (output_pos == std::string::npos) break;
          size_t name_start = output_pos + sizeof("output \"") - 1;
          size_t name_end = buf.find('"', name_start);
          std::string output_name = (name_end != std::string::npos)
                                      ? buf.substr(name_start, name_end - name_start)
                                      : std::string {};
          size_t brace_open = buf.find('{', output_pos);
          if (brace_open == std::string::npos) break;
          size_t brace_close = buf.find("}\n", brace_open);
          if (brace_close == std::string::npos) brace_close = buf.find('}', brace_open);
          if (brace_close == std::string::npos) break;

          std::string header = buf.substr(output_pos, brace_open - output_pos);
          std::string block = buf.substr(brace_open, brace_close - brace_open);

          OutputLayoutEntry entry;
          entry.name = output_name;
          entry.is_evdi = is_apollo_evdi_identity({}, {}, block) ||
                          matches_sysfs_evdi_connector(output_name, sysfs_conns);

          int x = 0, y = 0, w = 0, h = 0, r = 0;
          bool have_pos = parse_position_line(block, x, y);
          bool have_mode = parse_current_mode(block, w, h, r);
          bool explicitly_disabled = header.find("enabled=#false") != std::string::npos;
          entry.enabled = !explicitly_disabled && have_pos && have_mode;
          entry.x = x;
          entry.y = y;
          entry.width = w;
          entry.height = h;
          entry.refresh_mhz = r;
          if (auto sc = parse_scale_in_block(block)) entry.scale = *sc;

          if (entry.enabled) {
            accumulate_extent(x, y, w, h, out.total_width, out.total_height);
          }

          if (entry.is_evdi) {
            if (!found_evdi) {
              out.evdi_output_name = entry.name;
              out.evdi_enabled = entry.enabled;
              out.evdi_offset_x = entry.x;
              out.evdi_offset_y = entry.y;
              out.evdi_current_width = entry.width;
              out.evdi_current_height = entry.height;
              out.evdi_scale = entry.scale;
              found_evdi = true;
            }
          } else if (entry.enabled) {
            out.other_enabled_outputs.push_back(std::move(entry));
          } else if (explicitly_disabled && !output_name.empty()) {
            out.other_disabled_outputs.push_back(std::move(entry));
          }

          pos = brace_close + 1;
        }

        return found_evdi;
      }

      std::optional<double> read_output_scale(const std::string &output_name) override {
        std::string kdl = read_kdl();
        if (kdl.empty()) return std::nullopt;
        std::string needle = "output \"" + output_name + "\"";
        size_t pos = kdl.find(needle);
        if (pos == std::string::npos) return std::nullopt;
        size_t brace_open = kdl.find('{', pos);
        if (brace_open == std::string::npos) return std::nullopt;
        size_t brace_close = kdl.find("}\n", brace_open);
        if (brace_close == std::string::npos) brace_close = kdl.find('}', brace_open);
        if (brace_close == std::string::npos) return std::nullopt;
        return parse_scale_in_block(std::string_view(kdl).substr(brace_open, brace_close - brace_open));
      }

      bool is_responsive(int timeout_ms) override {
        int sec = std::max(timeout_ms / 1000, 1);
        int ms = timeout_ms % 1000;
        char cmd[128];
        std::snprintf(cmd, sizeof(cmd), "timeout %d.%03d cosmic-randr list >/dev/null 2>&1", sec, ms);
        std::string ignored;
        return run_command_capture(cmd, ignored) == 0;
      }

      bool is_apply_responsive(int timeout_ms) override {
        int sec = std::max(timeout_ms / 1000, 1);
        int ms = timeout_ms % 1000;
        char read_cmd[128];
        std::snprintf(read_cmd, sizeof(read_cmd), "timeout %d.%03d cosmic-randr list --kdl 2>/dev/null", sec, ms);
        std::string kdl;
        if (run_command_capture(read_cmd, kdl) != 0 || kdl.empty()) return false;

        char write_cmd[128];
        std::snprintf(write_cmd, sizeof(write_cmd), "timeout %d.%03d cosmic-randr kdl >/dev/null 2>/dev/null", sec, ms);
        return run_command_with_input(write_cmd, kdl) == 0;
      }

      static bool apply_kdl_sync(const std::vector<std::string> &disable_set,
                                 const std::vector<OutputLayoutEntry> &enable_set) {
        std::string current = read_kdl();
        if (current.empty()) return false;

        auto in_disable = [&](std::string_view n) {
          return std::any_of(disable_set.begin(), disable_set.end(), [&](const auto &s) { return s == n; });
        };
        auto find_enable = [&](std::string_view n) -> const OutputLayoutEntry * {
          for (const auto &e : enable_set) {
            if (e.name == n) return &e;
          }
          return nullptr;
        };

        std::string out;
        out.reserve(current.size() + 64);
        size_t pos = 0;
        int enabled_count = 0;

        while (pos < current.size()) {
          size_t out_pos = current.find("output \"", pos);
          if (out_pos == std::string::npos) {
            out.append(current, pos, current.size() - pos);
            break;
          }
          out.append(current, pos, out_pos - pos);

          size_t name_start = out_pos + sizeof("output \"") - 1;
          size_t name_end = current.find('"', name_start);
          size_t brace_open = current.find('{', out_pos);
          if (name_end == std::string::npos || brace_open == std::string::npos) {
            out.append(current, out_pos, current.size() - out_pos);
            break;
          }
          std::string output_name = current.substr(name_start, name_end - name_start);
          std::string header = current.substr(out_pos, brace_open - out_pos);

          const OutputLayoutEntry *enable_entry = find_enable(output_name);
          bool want_disable = in_disable(output_name);
          if (want_disable || enable_entry) {
            const char *target = want_disable ? "enabled=#false" : "enabled=#true";
            size_t en_pos = header.find("enabled=#");
            if (en_pos != std::string::npos) {
              size_t en_end = header.find_first_of(" \t{", en_pos);
              if (en_end == std::string::npos) en_end = header.size();
              header.replace(en_pos, en_end - en_pos, target);
            } else {
              header += " ";
              header += target;
            }
          }
          if (header.find("enabled=#true") != std::string::npos) {
            enabled_count++;
          }
          out.append(header);

          size_t brace_close = current.find("}\n", brace_open);
          if (brace_close == std::string::npos) brace_close = current.find('}', brace_open);
          if (brace_close == std::string::npos) {
            out.append(current, brace_open, current.size() - brace_open);
            break;
          }

          std::string body = current.substr(brace_open, brace_close - brace_open);
          if (enable_entry && enable_entry->width > 0 && enable_entry->height > 0 && enable_entry->refresh_mhz > 0) {
            char mode_prefix[64];
            std::snprintf(mode_prefix, sizeof(mode_prefix), "mode %d %d %d",
                          enable_entry->width, enable_entry->height, enable_entry->refresh_mhz);
            size_t m_pos = body.find(mode_prefix);
            if (m_pos != std::string::npos) {
              size_t cur_pos = 0;
              while ((cur_pos = body.find(" current=#true", cur_pos)) != std::string::npos) {
                body.erase(cur_pos, sizeof(" current=#true") - 1);
              }
              m_pos = body.find(mode_prefix);
              if (m_pos != std::string::npos) {
                size_t m_eol = body.find('\n', m_pos);
                if (m_eol == std::string::npos) m_eol = body.size();
                body.insert(m_eol, " current=#true");
              }
            }
          }
          out.append(body);
          pos = brace_close;
        }

        if (enabled_count == 0) {
          BOOST_LOG(warning) << "[cosmic] Refusing KDL apply that would leave 0 enabled outputs";
          return false;
        }

        return run_command_with_input("timeout 20 cosmic-randr kdl >/dev/null 2>/tmp/apollo-last-kdl-stderr.log", out) == 0;
      }

      static bool cosmic_randr_toggle(const std::string &output_name, bool enable) {
        std::string cmd = std::string("timeout 20 cosmic-randr ") +
                          (enable ? "enable " : "disable ") +
                          shell_quote(output_name) + " >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd, ignored) == 0;
      }

      static bool poll_output_state(const std::string &name, bool enabled, int max_ms) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_ms);
        const std::string needle = "output \"" + name + "\"";
        while (std::chrono::steady_clock::now() < deadline) {
          std::string kdl = read_kdl();
          if (kdl.empty()) return false;
          size_t pos = kdl.find(needle);
          if (pos == std::string::npos) {
            if (!enabled) return true;
          } else {
            size_t line_end = kdl.find('\n', pos);
            std::string_view header(kdl.data() + pos,
                                    line_end == std::string::npos ? kdl.size() - pos : line_end - pos);
            if (header.find(enabled ? "enabled=#true" : "enabled=#false") != std::string_view::npos) {
              return true;
            }
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        return false;
      }

      bool ensure_output_enabled(const std::string &output_name) override {
        OutputLayoutEntry e;
        e.name = output_name;
        return apply_kdl_sync({}, {e});
      }

      bool apply_mode_and_scale(const std::string &output_name,
                                int width,
                                int height,
                                int /*refresh_hz*/,
                                double scale) override {
        char cmd[512];
        if (scale > 0.0) {
          std::snprintf(cmd, sizeof(cmd),
                        "timeout 20 cosmic-randr mode --scale %g %s %d %d >/dev/null 2>&1",
                        scale, shell_quote(output_name).c_str(), width, height);
        } else {
          std::snprintf(cmd, sizeof(cmd),
                        "timeout 20 cosmic-randr mode %s %d %d >/dev/null 2>&1",
                        shell_quote(output_name).c_str(), width, height);
        }
        std::string ignored;
        return run_command_capture(cmd, ignored) == 0;
      }

      bool isolate_evdi_and_apply(const std::string &evdi_name,
                                  int width,
                                  int height,
                                  int refresh_hz,
                                  double scale,
                                  const std::vector<OutputLayoutEntry> &physicals_to_disable,
                                  const std::atomic<bool> &abort_requested,
                                  bool &inline_rollback_done) override {
        inline_rollback_done = false;
        if (!evdi_name.empty()) {
          cosmic_randr_toggle(evdi_name, true);
          std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }

        std::vector<OutputLayoutEntry> already_disabled;
        auto rollback_partial = [&](const std::string &reason) {
          BOOST_LOG(warning) << "[cosmic] " << reason << " — rolling back "
                             << already_disabled.size() << " disables";
          for (const auto &entry : already_disabled) {
            cosmic_randr_toggle(entry.name, true);
          }
          if (verify_outputs_enabled(physicals_to_disable, 3000)) {
            inline_rollback_done = true;
          }
        };

        for (const auto &target : physicals_to_disable) {
          if (abort_requested.load(std::memory_order_acquire)) {
            rollback_partial("Session ended while split-disable was running");
            return false;
          }
          BOOST_LOG(info) << "[cosmic] Split disable: " << target.name;
          already_disabled.push_back(target);
          if (!cosmic_randr_toggle(target.name, false)) {
            rollback_partial("Split disable failed for " + target.name);
            return false;
          }
          if (!poll_output_state(target.name, false, 10000)) {
            rollback_partial("Output " + target.name + " did not confirm disabled within 10s");
            return false;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        }

        if (abort_requested.load(std::memory_order_acquire)) {
          rollback_partial("Session ended just as split-disable completed");
          return false;
        }

        if (!evdi_name.empty() && width > 0 && height > 0) {
          apply_mode_and_scale(evdi_name, width, height, refresh_hz, scale);
          std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        return true;
      }

      bool wait_evdi_unplugged_for_restore(int timeout_ms) override {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        const auto sysfs_conns = sysfs_evdi_connectors();
        while (std::chrono::steady_clock::now() < deadline) {
          std::this_thread::sleep_for(std::chrono::milliseconds(150));
          std::string kdl = read_kdl();
          if (kdl.empty()) continue;

          size_t evdi_pos = kdl.find("APOLLO VDISP");
          if (evdi_pos == std::string::npos) {
            evdi_pos = kdl.find("make=\"Arlotto Comnet Inc\" model=\"APV");
          }
          if (evdi_pos == std::string::npos) {
            bool any_sysfs = false;
            for (const auto &c : sysfs_conns) {
              if (kdl.find("output \"" + c + "\"") != std::string::npos) {
                any_sysfs = true;
                break;
              }
            }
            if (!any_sysfs) return true;
            continue;
          }
          size_t header_pos = kdl.rfind("output \"", evdi_pos);
          if (header_pos != std::string::npos) {
            size_t header_end = kdl.find('{', header_pos);
            if (header_end != std::string::npos) {
              std::string_view header(kdl.data() + header_pos, header_end - header_pos);
              if (header.find("enabled=#false") != std::string_view::npos) {
                return true;
              }
            }
          }
        }
        return false;
      }

      bool restore_outputs(const std::vector<OutputLayoutEntry> &targets) override {
        return apply_kdl_sync({}, targets);
      }

      bool verify_outputs_enabled(const std::vector<OutputLayoutEntry> &targets, int timeout_ms) override {
        for (const auto &t : targets) {
          if (!poll_output_state(t.name, true, timeout_ms)) {
            return false;
          }
        }
        return true;
      }

      bool needs_systemd_restart_fallback() const override {
        return true;
      }

      bool supports_tiling_toggle() const override {
        return true;
      }

      static std::string autotile_cfg() {
        const char *home = std::getenv("HOME");
        return home ? std::string(home) + "/.config/cosmic/com.system76.CosmicComp/v1/autotile" : "";
      }
      static std::string behavior_cfg() {
        const char *home = std::getenv("HOME");
        return home ? std::string(home) + "/.config/cosmic/com.system76.CosmicComp/v1/autotile_behavior" : "";
      }
      static std::string autotile_state() {
        auto dir = cache_dir();
        return dir.empty() ? "" : dir + "/prev-autotile";
      }
      static std::string behavior_state() {
        auto dir = cache_dir();
        return dir.empty() ? "" : dir + "/prev-autotile-behavior";
      }

      bool has_pending_tiling_restore() const override {
        auto a = autotile_state();
        auto b = behavior_state();
        return (!a.empty() && ::access(a.c_str(), F_OK) == 0) ||
               (!b.empty() && ::access(b.c_str(), F_OK) == 0);
      }

      bool disable_tiling() override {
        auto acfg = autotile_cfg(), bcfg = behavior_cfg();
        auto astate = autotile_state(), bstate = behavior_state();
        if (acfg.empty() || bcfg.empty() || astate.empty() || bstate.empty()) return false;

        if (::access(astate.c_str(), F_OK) != 0) {
          std::string cur = read_small_file(acfg);
          if (cur.empty()) cur = "true";
          if (!write_small_file(astate, cur)) return false;
        }
        if (::access(bstate.c_str(), F_OK) != 0) {
          std::string cur = read_small_file(bcfg);
          if (cur.empty()) cur = "PerWorkspace";
          if (!write_small_file(bstate, cur)) return false;
        }
        if (!write_small_file(bcfg, "Global")) return false;
        if (!write_small_file(acfg, "false")) return false;
        return true;
      }

      bool restore_tiling() override {
        auto acfg = autotile_cfg(), bcfg = behavior_cfg();
        auto astate = autotile_state(), bstate = behavior_state();
        if (acfg.empty() || bcfg.empty() || astate.empty() || bstate.empty()) return false;

        bool have_a = ::access(astate.c_str(), F_OK) == 0;
        bool have_b = ::access(bstate.c_str(), F_OK) == 0;
        if (!have_a && !have_b) return true;

        bool ok = true;
        if (have_a) {
          std::string val = read_small_file(astate);
          if (val.empty()) val = "true";
          if (write_small_file(acfg, val)) std::remove(astate.c_str());
          else ok = false;
        }
        if (have_b) {
          std::string val = read_small_file(bstate);
          if (val.empty()) val = "PerWorkspace";
          if (write_small_file(bcfg, val)) std::remove(bstate.c_str());
          else ok = false;
        }
        return ok;
      }
    };

    // =========================================================================
    // 3. KDE Plasma Backend (kscreen-doctor -j)
    // =========================================================================
    class KdeKscreenBackend final : public DisplayBackend {
    public:
      std::string name() const override {
        return "kde-kscreen";
      }

      static std::optional<nlohmann::json> fetch_json() {
        std::string raw;
        if (run_command_capture("timeout 3 kscreen-doctor -j 2>/dev/null", raw) != 0 || raw.empty()) {
          return std::nullopt;
        }
        try {
          return nlohmann::json::parse(raw);
        } catch (...) {
          return std::nullopt;
        }
      }

      static std::string find_best_mode_id(const nlohmann::json &out_obj, int w, int h, int hz) {
        if (!out_obj.contains("modes") || !out_obj["modes"].is_array()) return {};
        std::string best_id;
        double best_score = 1e18;
        for (const auto &m : out_obj["modes"]) {
          if (!m.contains("size") || !m["size"].is_object()) continue;
          int mw = m["size"].value("width", 0);
          int mh = m["size"].value("height", 0);
          double mhz = m.value("refreshRate", 60.0);
          std::string id = m.contains("id") ? (m["id"].is_string() ? m["id"].get<std::string>() : std::to_string(m["id"].get<int>())) : "";
          if (id.empty()) continue;

          double score = (mw == w && mh == h)
                           ? (hz > 0 ? std::abs(mhz - hz) : 0.0)
                           : (1e6 + std::abs(mw - w) * 10.0 + std::abs(mh - h) * 10.0);
          if (best_id.empty() || score < best_score) {
            best_id = id;
            best_score = score;
          }
        }
        return best_id;
      }

      bool query_layout(CompositorLayout &out) override {
        auto doc = fetch_json();
        if (!doc || !doc->contains("outputs") || !(*doc)["outputs"].is_array()) return false;

        out = {};
        bool found_evdi = false;
        const auto sysfs_conns = sysfs_evdi_connectors();

        for (const auto &o : (*doc)["outputs"]) {
          if (!o.value("connected", true)) continue;
          OutputLayoutEntry entry;
          entry.name = o.value("name", "");
          entry.vendor = o.value("vendor", "");
          entry.product = o.value("model", o.value("name", ""));
          entry.enabled = o.value("enabled", false);
          entry.primary = (o.value("priority", 0) == 1) || o.value("primary", false);
          entry.scale = o.value("scale", 1.0);
          entry.transform = static_cast<uint32_t>(o.value("rotation", 1));
          if (o.contains("pos") && o["pos"].is_object()) {
            entry.x = o["pos"].value("x", 0);
            entry.y = o["pos"].value("y", 0);
          }
          if (o.contains("size") && o["size"].is_object()) {
            entry.width = o["size"].value("width", 0);
            entry.height = o["size"].value("height", 0);
          }
          if (o.contains("currentModeId")) {
            entry.mode_id = o["currentModeId"].is_string()
                              ? o["currentModeId"].get<std::string>()
                              : std::to_string(o["currentModeId"].get<int>());
          }
          if (o.contains("modes") && o["modes"].is_array() && !entry.mode_id.empty()) {
            for (const auto &m : o["modes"]) {
              std::string mid = m.contains("id") ? (m["id"].is_string() ? m["id"].get<std::string>() : std::to_string(m["id"].get<int>())) : "";
              if (mid == entry.mode_id) {
                entry.refresh_mhz = static_cast<int>(std::llround(m.value("refreshRate", 60.0) * 1000.0));
                if (m.contains("size") && m["size"].is_object()) {
                  entry.width = m["size"].value("width", entry.width);
                  entry.height = m["size"].value("height", entry.height);
                }
                break;
              }
            }
          }

          entry.is_evdi = is_apollo_evdi_identity(entry.vendor, entry.product, o.dump()) ||
                          matches_sysfs_evdi_connector(entry.name, sysfs_conns);

          if (entry.enabled) {
            accumulate_extent(entry.x, entry.y, entry.width, entry.height, out.total_width, out.total_height);
          }
          if (entry.is_evdi) {
            if (!found_evdi) {
              out.evdi_output_name = entry.name;
              out.evdi_enabled = entry.enabled;
              out.evdi_offset_x = entry.x;
              out.evdi_offset_y = entry.y;
              out.evdi_current_width = entry.width;
              out.evdi_current_height = entry.height;
              out.evdi_scale = entry.scale;
              found_evdi = true;
            }
          } else if (entry.enabled) {
            out.other_enabled_outputs.push_back(std::move(entry));
          } else {
            out.other_disabled_outputs.push_back(std::move(entry));
          }
        }
        return found_evdi;
      }

      std::optional<double> read_output_scale(const std::string &output_name) override {
        auto doc = fetch_json();
        if (!doc || !doc->contains("outputs")) return std::nullopt;
        for (const auto &o : (*doc)["outputs"]) {
          if (o.value("name", "") == output_name) {
            return o.value("scale", 1.0);
          }
        }
        return std::nullopt;
      }

      bool is_responsive(int /*timeout_ms*/) override {
        return fetch_json().has_value();
      }

      bool is_apply_responsive(int timeout_ms) override {
        return is_responsive(timeout_ms);
      }

      bool ensure_output_enabled(const std::string &output_name) override {
        std::string cmd = "timeout 10 kscreen-doctor " + shell_quote("output." + output_name + ".enable") + " >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd, ignored) == 0;
      }

      bool apply_mode_and_scale(const std::string &output_name,
                                int width,
                                int height,
                                int refresh_hz,
                                double scale) override {
        auto doc = fetch_json();
        std::string mode_id;
        if (doc && doc->contains("outputs")) {
          for (const auto &o : (*doc)["outputs"]) {
            if (o.value("name", "") == output_name) {
              mode_id = find_best_mode_id(o, width, height, refresh_hz);
              break;
            }
          }
        }
        std::ostringstream cmd;
        cmd << "timeout 10 kscreen-doctor";
        cmd << " " << shell_quote("output." + output_name + ".enable");
        if (!mode_id.empty()) {
          cmd << " " << shell_quote("output." + output_name + ".mode." + mode_id);
        }
        if (scale > 0.0) {
          cmd << " " << shell_quote("output." + output_name + ".scale." + std::to_string(scale));
        }
        cmd << " >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd.str(), ignored) == 0;
      }

      bool isolate_evdi_and_apply(const std::string &evdi_name,
                                  int width,
                                  int height,
                                  int refresh_hz,
                                  double scale,
                                  const std::vector<OutputLayoutEntry> &physicals_to_disable,
                                  const std::atomic<bool> &abort_requested,
                                  bool &inline_rollback_done) override {
        inline_rollback_done = false;
        if (abort_requested.load(std::memory_order_acquire)) return false;

        auto doc = fetch_json();
        std::string mode_id;
        if (doc && doc->contains("outputs")) {
          for (const auto &o : (*doc)["outputs"]) {
            if (o.value("name", "") == evdi_name) {
              mode_id = find_best_mode_id(o, width, height, refresh_hz);
              break;
            }
          }
        }

        std::ostringstream cmd;
        cmd << "timeout 10 kscreen-doctor";
        cmd << " " << shell_quote("output." + evdi_name + ".enable");
        if (!mode_id.empty()) cmd << " " << shell_quote("output." + evdi_name + ".mode." + mode_id);
        if (scale > 0.0) cmd << " " << shell_quote("output." + evdi_name + ".scale." + std::to_string(scale));
        cmd << " " << shell_quote("output." + evdi_name + ".position.0,0");
        cmd << " " << shell_quote("output." + evdi_name + ".priority.1");
        for (const auto &p : physicals_to_disable) {
          cmd << " " << shell_quote("output." + p.name + ".disable");
        }
        cmd << " >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd.str(), ignored) == 0;
      }

      bool wait_evdi_unplugged_for_restore(int timeout_ms) override {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::min(timeout_ms, 2000));
        while (std::chrono::steady_clock::now() < deadline) {
          CompositorLayout layout {};
          if (!query_layout(layout)) return true;
          std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        return true;
      }

      bool restore_outputs(const std::vector<OutputLayoutEntry> &targets) override {
        if (targets.empty()) return false;
        std::ostringstream cmd;
        cmd << "timeout 10 kscreen-doctor";
        int prio = 2;
        for (const auto &t : targets) {
          cmd << " " << shell_quote("output." + t.name + ".enable");
          if (!t.mode_id.empty()) {
            cmd << " " << shell_quote("output." + t.name + ".mode." + t.mode_id);
          }
          cmd << " " << shell_quote("output." + t.name + ".position." + std::to_string(t.x) + "," + std::to_string(t.y));
          if (t.scale > 0.0) {
            cmd << " " << shell_quote("output." + t.name + ".scale." + std::to_string(t.scale));
          }
          if (t.transform > 0) {
            std::string rot = "normal";
            if (t.transform == 2) rot = "left";
            else if (t.transform == 4) rot = "inverted";
            else if (t.transform == 8) rot = "right";
            cmd << " " << shell_quote("output." + t.name + ".rotation." + rot);
          }
          cmd << " " << shell_quote("output." + t.name + ".priority." + std::to_string(t.primary ? 1 : prio++));
        }
        cmd << " >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd.str(), ignored) == 0;
      }

      bool verify_outputs_enabled(const std::vector<OutputLayoutEntry> &targets, int timeout_ms) override {
        return default_verify_enabled(*this, targets, timeout_ms);
      }
    };

    // =========================================================================
    // 4. Hyprland Backend (hyprctl monitors all -j)
    // =========================================================================
    class HyprlandBackend final : public DisplayBackend {
    public:
      std::string name() const override {
        return "hyprland";
      }

      static std::optional<nlohmann::json> fetch_json() {
        std::string raw;
        if (run_command_capture("timeout 3 hyprctl monitors all -j 2>/dev/null", raw) != 0 || raw.empty()) {
          return std::nullopt;
        }
        try {
          return nlohmann::json::parse(raw);
        } catch (...) {
          return std::nullopt;
        }
      }

      bool query_layout(CompositorLayout &out) override {
        auto doc = fetch_json();
        if (!doc || !doc->is_array()) return false;

        out = {};
        bool found_evdi = false;
        const auto sysfs_conns = sysfs_evdi_connectors();

        for (const auto &o : *doc) {
          OutputLayoutEntry entry;
          entry.name = o.value("name", "");
          entry.vendor = o.value("make", "");
          entry.product = o.value("model", "");
          entry.serial = o.value("serial", "");
          entry.enabled = !o.value("disabled", false);
          entry.x = o.value("x", 0);
          entry.y = o.value("y", 0);
          entry.width = o.value("width", 0);
          entry.height = o.value("height", 0);
          entry.refresh_mhz = static_cast<int>(std::llround(o.value("refreshRate", 60.0) * 1000.0));
          entry.scale = o.value("scale", 1.0);
          entry.transform = static_cast<uint32_t>(o.value("transform", 0));
          entry.is_evdi = is_apollo_evdi_identity(entry.vendor, entry.product, o.value("description", "")) ||
                          matches_sysfs_evdi_connector(entry.name, sysfs_conns);

          if (entry.enabled) {
            accumulate_extent(entry.x, entry.y, entry.width, entry.height, out.total_width, out.total_height);
          }
          if (entry.is_evdi) {
            if (!found_evdi) {
              out.evdi_output_name = entry.name;
              out.evdi_enabled = entry.enabled;
              out.evdi_offset_x = entry.x;
              out.evdi_offset_y = entry.y;
              out.evdi_current_width = entry.width;
              out.evdi_current_height = entry.height;
              out.evdi_scale = entry.scale;
              found_evdi = true;
            }
          } else if (entry.enabled) {
            out.other_enabled_outputs.push_back(std::move(entry));
          } else {
            out.other_disabled_outputs.push_back(std::move(entry));
          }
        }
        return found_evdi;
      }

      std::optional<double> read_output_scale(const std::string &output_name) override {
        auto doc = fetch_json();
        if (!doc || !doc->is_array()) return std::nullopt;
        for (const auto &o : *doc) {
          if (o.value("name", "") == output_name) return o.value("scale", 1.0);
        }
        return std::nullopt;
      }

      bool is_responsive(int /*timeout_ms*/) override { return fetch_json().has_value(); }
      bool is_apply_responsive(int timeout_ms) override { return is_responsive(timeout_ms); }

      bool ensure_output_enabled(const std::string &output_name) override {
        std::string rule = output_name + ",preferred,auto,1";
        std::string cmd = "timeout 5 hyprctl keyword monitor " + shell_quote(rule) + " >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd, ignored) == 0;
      }

      bool apply_mode_and_scale(const std::string &output_name, int w, int h, int hz, double scale) override {
        std::ostringstream rule;
        rule << output_name << "," << w << "x" << h << "@" << (hz > 0 ? hz : 60) << ",auto," << (scale > 0.0 ? scale : 1.0);
        std::string cmd = "timeout 5 hyprctl keyword monitor " + shell_quote(rule.str()) + " >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd, ignored) == 0;
      }

      bool isolate_evdi_and_apply(const std::string &evdi_name,
                                  int width,
                                  int height,
                                  int refresh_hz,
                                  double scale,
                                  const std::vector<OutputLayoutEntry> &physicals_to_disable,
                                  const std::atomic<bool> &abort_requested,
                                  bool &inline_rollback_done) override {
        inline_rollback_done = false;
        if (abort_requested.load(std::memory_order_acquire)) return false;
        std::ostringstream batch;
        batch << "keyword monitor " << evdi_name << "," << width << "x" << height << "@"
              << (refresh_hz > 0 ? refresh_hz : 60) << ",0x0," << (scale > 0.0 ? scale : 1.0);
        for (const auto &p : physicals_to_disable) {
          batch << " ; keyword monitor " << p.name << ",disable";
        }
        std::string cmd = "timeout 10 hyprctl --batch " + shell_quote(batch.str()) + " >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd, ignored) == 0;
      }

      bool wait_evdi_unplugged_for_restore(int timeout_ms) override {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::min(timeout_ms, 2000));
        while (std::chrono::steady_clock::now() < deadline) {
          CompositorLayout layout {};
          if (!query_layout(layout)) return true;
          std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        return true;
      }

      bool restore_outputs(const std::vector<OutputLayoutEntry> &targets) override {
        if (targets.empty()) return false;
        std::ostringstream batch;
        for (size_t i = 0; i < targets.size(); ++i) {
          const auto &t = targets[i];
          if (i > 0) batch << " ; ";
          batch << "keyword monitor " << t.name << ",";
          if (t.width > 0 && t.height > 0) {
            double hz = t.refresh_mhz > 0 ? (t.refresh_mhz / 1000.0) : 60.0;
            batch << t.width << "x" << t.height << "@" << hz;
          } else {
            batch << "preferred";
          }
          batch << "," << t.x << "x" << t.y << "," << (t.scale > 0.0 ? t.scale : 1.0);
          if (t.transform > 0) {
            batch << ",transform," << t.transform;
          }
        }
        std::string cmd = "timeout 10 hyprctl --batch " + shell_quote(batch.str()) + " >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd, ignored) == 0;
      }

      bool verify_outputs_enabled(const std::vector<OutputLayoutEntry> &targets, int timeout_ms) override {
        return default_verify_enabled(*this, targets, timeout_ms);
      }
    };

    // =========================================================================
    // 5. wlroots Backend (wlr-randr --json — Sway, River, Labwc, Wayfire)
    // =========================================================================
    class WlrootsBackend final : public DisplayBackend {
    public:
      std::string name() const override {
        return "wlroots";
      }

      static std::optional<nlohmann::json> fetch_json() {
        std::string raw;
        if (run_command_capture("timeout 3 wlr-randr --json 2>/dev/null", raw) != 0 || raw.empty()) {
          return std::nullopt;
        }
        try {
          return nlohmann::json::parse(raw);
        } catch (...) {
          return std::nullopt;
        }
      }

      bool query_layout(CompositorLayout &out) override {
        auto doc = fetch_json();
        if (!doc || !doc->is_array()) return false;

        out = {};
        bool found_evdi = false;
        const auto sysfs_conns = sysfs_evdi_connectors();

        for (const auto &o : *doc) {
          OutputLayoutEntry entry;
          entry.name = o.value("name", "");
          entry.vendor = o.value("make", "");
          entry.product = o.value("model", "");
          entry.serial = o.value("serial", "");
          entry.enabled = o.value("enabled", false);
          entry.scale = o.value("scale", 1.0);
          if (o.contains("position") && o["position"].is_object()) {
            entry.x = o["position"].value("x", 0);
            entry.y = o["position"].value("y", 0);
          }
          if (o.contains("modes") && o["modes"].is_array()) {
            for (const auto &m : o["modes"]) {
              if (m.value("current", false)) {
                entry.width = m.value("width", 0);
                entry.height = m.value("height", 0);
                entry.refresh_mhz = static_cast<int>(std::llround(m.value("refresh", 60.0) * 1000.0));
                break;
              }
            }
          }
          entry.is_evdi = is_apollo_evdi_identity(entry.vendor, entry.product, o.value("description", "")) ||
                          matches_sysfs_evdi_connector(entry.name, sysfs_conns);

          if (entry.enabled) {
            accumulate_extent(entry.x, entry.y, entry.width, entry.height, out.total_width, out.total_height);
          }
          if (entry.is_evdi) {
            if (!found_evdi) {
              out.evdi_output_name = entry.name;
              out.evdi_enabled = entry.enabled;
              out.evdi_offset_x = entry.x;
              out.evdi_offset_y = entry.y;
              out.evdi_current_width = entry.width;
              out.evdi_current_height = entry.height;
              out.evdi_scale = entry.scale;
              found_evdi = true;
            }
          } else if (entry.enabled) {
            out.other_enabled_outputs.push_back(std::move(entry));
          } else {
            out.other_disabled_outputs.push_back(std::move(entry));
          }
        }
        return found_evdi;
      }

      std::optional<double> read_output_scale(const std::string &output_name) override {
        auto doc = fetch_json();
        if (!doc || !doc->is_array()) return std::nullopt;
        for (const auto &o : *doc) {
          if (o.value("name", "") == output_name) return o.value("scale", 1.0);
        }
        return std::nullopt;
      }

      bool is_responsive(int /*timeout_ms*/) override { return fetch_json().has_value(); }
      bool is_apply_responsive(int timeout_ms) override { return is_responsive(timeout_ms); }

      bool ensure_output_enabled(const std::string &output_name) override {
        std::string cmd = "timeout 10 wlr-randr --output " + shell_quote(output_name) + " --on >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd, ignored) == 0;
      }

      bool apply_mode_and_scale(const std::string &output_name, int w, int h, int hz, double scale) override {
        std::ostringstream cmd;
        cmd << "timeout 10 wlr-randr --output " << shell_quote(output_name) << " --on";
        if (w > 0 && h > 0) {
          cmd << " --mode " << w << "x" << h;
          if (hz > 0) cmd << "@" << hz << "Hz";
        }
        if (scale > 0.0) {
          cmd << " --scale " << scale;
        }
        cmd << " >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd.str(), ignored) == 0;
      }

      bool isolate_evdi_and_apply(const std::string &evdi_name,
                                  int width,
                                  int height,
                                  int refresh_hz,
                                  double scale,
                                  const std::vector<OutputLayoutEntry> &physicals_to_disable,
                                  const std::atomic<bool> &abort_requested,
                                  bool &inline_rollback_done) override {
        inline_rollback_done = false;
        if (abort_requested.load(std::memory_order_acquire)) return false;

        std::ostringstream cmd;
        cmd << "timeout 10 wlr-randr --output " << shell_quote(evdi_name) << " --on --pos 0,0";
        if (width > 0 && height > 0) {
          cmd << " --mode " << width << "x" << height;
          if (refresh_hz > 0) cmd << "@" << refresh_hz << "Hz";
        }
        if (scale > 0.0) cmd << " --scale " << scale;
        for (const auto &p : physicals_to_disable) {
          cmd << " --output " << shell_quote(p.name) << " --off";
        }
        cmd << " >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd.str(), ignored) == 0;
      }

      bool wait_evdi_unplugged_for_restore(int timeout_ms) override {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::min(timeout_ms, 2000));
        while (std::chrono::steady_clock::now() < deadline) {
          CompositorLayout layout {};
          if (!query_layout(layout)) return true;
          std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        return true;
      }

      bool restore_outputs(const std::vector<OutputLayoutEntry> &targets) override {
        if (targets.empty()) return false;
        std::ostringstream cmd;
        cmd << "timeout 10 wlr-randr";
        for (const auto &t : targets) {
          cmd << " --output " << shell_quote(t.name) << " --on";
          if (t.width > 0 && t.height > 0) {
            cmd << " --mode " << t.width << "x" << t.height;
          }
          cmd << " --pos " << t.x << "," << t.y;
          if (t.scale > 0.0) cmd << " --scale " << t.scale;
        }
        cmd << " >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd.str(), ignored) == 0;
      }

      bool verify_outputs_enabled(const std::vector<OutputLayoutEntry> &targets, int timeout_ms) override {
        return default_verify_enabled(*this, targets, timeout_ms);
      }
    };

    // =========================================================================
    // 6. X11 RandR Backend (xrandr)
    // =========================================================================
    class X11RandrBackend final : public DisplayBackend {
    public:
      std::string name() const override {
        return "x11-randr";
      }

      bool query_layout(CompositorLayout &out) override {
        std::string raw;
        if (run_command_capture("timeout 3 xrandr --query 2>/dev/null", raw) != 0 || raw.empty()) {
          return false;
        }

        out = {};
        bool found_evdi = false;
        const auto sysfs_conns = sysfs_evdi_connectors();

        std::istringstream ss(raw);
        std::string line;
        while (std::getline(ss, line)) {
          auto conn_pos = line.find(" connected ");
          if (conn_pos == std::string::npos) continue;

          std::string output_name = line.substr(0, conn_pos);
          // Trim trailing whitespace from output_name
          while (!output_name.empty() && output_name.back() == ' ') output_name.pop_back();

          OutputLayoutEntry entry;
          entry.name = output_name;
          entry.primary = line.find(" primary ") != std::string::npos;
          entry.is_evdi = matches_sysfs_evdi_connector(output_name, sysfs_conns);

          // Parse geometry WxH+X+Y on the header line if active.
          std::istringstream ls(line.substr(conn_pos + 11));
          std::string tok;
          while (ls >> tok) {
            int gw = 0, gh = 0, gx = 0, gy = 0;
            if (std::sscanf(tok.c_str(), "%dx%d+%d+%d", &gw, &gh, &gx, &gy) == 4) {
              entry.enabled = true;
              entry.width = gw;
              entry.height = gh;
              entry.x = gx;
              entry.y = gy;
              break;
            }
          }

          if (entry.enabled) {
            accumulate_extent(entry.x, entry.y, entry.width, entry.height, out.total_width, out.total_height);
          }

          if (entry.is_evdi) {
            if (!found_evdi) {
              out.evdi_output_name = entry.name;
              out.evdi_enabled = entry.enabled;
              out.evdi_offset_x = entry.x;
              out.evdi_offset_y = entry.y;
              out.evdi_current_width = entry.width;
              out.evdi_current_height = entry.height;
              out.evdi_scale = 1.0;
              found_evdi = true;
            }
          } else if (entry.enabled) {
            out.other_enabled_outputs.push_back(std::move(entry));
          } else {
            out.other_disabled_outputs.push_back(std::move(entry));
          }
        }
        return found_evdi;
      }

      std::optional<double> read_output_scale(const std::string & /*output_name*/) override {
        return std::nullopt;
      }

      bool is_responsive(int /*timeout_ms*/) override {
        std::string ignored;
        return run_command_capture("timeout 2 xrandr --query >/dev/null 2>&1", ignored) == 0;
      }

      bool is_apply_responsive(int timeout_ms) override { return is_responsive(timeout_ms); }

      bool ensure_output_enabled(const std::string &output_name) override {
        std::string cmd = "timeout 5 xrandr --output " + shell_quote(output_name) + " --auto >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd, ignored) == 0;
      }

      bool apply_mode_and_scale(const std::string &output_name, int w, int h, int hz, double /*scale*/) override {
        std::ostringstream cmd;
        cmd << "timeout 5 xrandr --output " << shell_quote(output_name) << " --mode " << w << "x" << h;
        if (hz > 0) cmd << " --rate " << hz;
        cmd << " >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd.str(), ignored) == 0;
      }

      bool isolate_evdi_and_apply(const std::string &evdi_name,
                                  int width,
                                  int height,
                                  int refresh_hz,
                                  double /*scale*/,
                                  const std::vector<OutputLayoutEntry> &physicals_to_disable,
                                  const std::atomic<bool> &abort_requested,
                                  bool &inline_rollback_done) override {
        inline_rollback_done = false;
        if (abort_requested.load(std::memory_order_acquire)) return false;

        std::ostringstream cmd;
        cmd << "timeout 5 xrandr --output " << shell_quote(evdi_name) << " --auto --pos 0x0 --primary";
        if (width > 0 && height > 0) {
          cmd << " --mode " << width << "x" << height;
          if (refresh_hz > 0) cmd << " --rate " << refresh_hz;
        }
        for (const auto &p : physicals_to_disable) {
          cmd << " --output " << shell_quote(p.name) << " --off";
        }
        cmd << " >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd.str(), ignored) == 0;
      }

      bool wait_evdi_unplugged_for_restore(int timeout_ms) override {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::min(timeout_ms, 1500));
        while (std::chrono::steady_clock::now() < deadline) {
          CompositorLayout layout {};
          if (!query_layout(layout)) return true;
          std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        return true;
      }

      bool restore_outputs(const std::vector<OutputLayoutEntry> &targets) override {
        if (targets.empty()) return false;
        std::ostringstream cmd;
        cmd << "timeout 5 xrandr";
        for (const auto &t : targets) {
          cmd << " --output " << shell_quote(t.name);
          if (t.width > 0 && t.height > 0) {
            cmd << " --mode " << t.width << "x" << t.height;
          } else {
            cmd << " --auto";
          }
          cmd << " --pos " << t.x << "x" << t.y;
          if (t.primary) cmd << " --primary";
        }
        cmd << " >/dev/null 2>&1";
        std::string ignored;
        return run_command_capture(cmd.str(), ignored) == 0;
      }

      bool verify_outputs_enabled(const std::vector<OutputLayoutEntry> &targets, int timeout_ms) override {
        return default_verify_enabled(*this, targets, timeout_ms);
      }
    };

    // =========================================================================
    // 7. Null / Fallback Backend
    // =========================================================================
    class NullDisplayBackend final : public DisplayBackend {
    public:
      std::string name() const override { return "none"; }
      bool query_layout(CompositorLayout &) override { return false; }
      std::optional<double> read_output_scale(const std::string &) override { return std::nullopt; }
      bool is_responsive(int) override { return false; }
      bool is_apply_responsive(int) override { return false; }
      bool ensure_output_enabled(const std::string &) override { return false; }
      bool apply_mode_and_scale(const std::string &, int, int, int, double) override { return false; }
      bool isolate_evdi_and_apply(const std::string &, int, int, int, double,
                                  const std::vector<OutputLayoutEntry> &,
                                  const std::atomic<bool> &, bool &) override { return false; }
      bool wait_evdi_unplugged_for_restore(int) override { return true; }
      bool restore_outputs(const std::vector<OutputLayoutEntry> &) override { return false; }
      bool verify_outputs_enabled(const std::vector<OutputLayoutEntry> &, int) override { return false; }
    };

  }  // namespace

  std::unique_ptr<DisplayBackend> create_display_backend() {
    auto env_str = [](const char *k) -> std::string {
      const char *v = std::getenv(k);
      return v ? std::string(v) : std::string {};
    };

    const std::string override_backend = to_lower(env_str("APOLLO_DISPLAY_BACKEND"));
    const std::string desktop = to_lower(env_str("XDG_CURRENT_DESKTOP") + ":" + env_str("XDG_SESSION_DESKTOP"));
    const bool has_wayland = !env_str("WAYLAND_DISPLAY").empty();
    const bool has_x11 = !env_str("DISPLAY").empty();

#ifdef SUNSHINE_HAS_GIO
    if (override_backend == "gnome" || override_backend == "gnome-mutter") {
      return std::make_unique<GnomeMutterBackend>();
    }
#endif
    if (override_backend == "cosmic") {
      return std::make_unique<CosmicBackend>();
    }
    if (override_backend == "kde" || override_backend == "kwin") {
      return std::make_unique<KdeKscreenBackend>();
    }
    if (override_backend == "hyprland") {
      return std::make_unique<HyprlandBackend>();
    }
    if (override_backend == "wlroots" || override_backend == "wlr") {
      return std::make_unique<WlrootsBackend>();
    }
    if (override_backend == "x11" || override_backend == "xrandr") {
      return std::make_unique<X11RandrBackend>();
    }

    auto try_responsive = [](std::unique_ptr<DisplayBackend> b) -> std::unique_ptr<DisplayBackend> {
      return (b && b->is_responsive()) ? std::move(b) : nullptr;
    };

    // Auto-detection order matched to active session environment
    if (desktop.find("cosmic") != std::string::npos && command_exists("cosmic-randr")) {
      return std::make_unique<CosmicBackend>();
    }
#ifdef SUNSHINE_HAS_GIO
    if (desktop.find("gnome") != std::string::npos ||
        desktop.find("ubuntu") != std::string::npos ||
        desktop.find("pop") != std::string::npos) {
      if (auto b = try_responsive(std::make_unique<GnomeMutterBackend>())) {
        return b;
      }
    }
#endif
    if (desktop.find("kde") != std::string::npos && command_exists("kscreen-doctor")) {
      return std::make_unique<KdeKscreenBackend>();
    }
    if ((!env_str("HYPRLAND_INSTANCE_SIGNATURE").empty() || desktop.find("hyprland") != std::string::npos) &&
        command_exists("hyprctl")) {
      return std::make_unique<HyprlandBackend>();
    }
    if (has_wayland) {
#ifdef SUNSHINE_HAS_GIO
      if (auto b = try_responsive(std::make_unique<GnomeMutterBackend>())) return b;
#endif
      if (command_exists("kscreen-doctor")) {
        if (auto b = try_responsive(std::make_unique<KdeKscreenBackend>())) return b;
      }
      if (command_exists("cosmic-randr")) {
        if (auto b = try_responsive(std::make_unique<CosmicBackend>())) return b;
      }
      if (command_exists("wlr-randr")) {
        if (auto b = try_responsive(std::make_unique<WlrootsBackend>())) return b;
      }
    }
    if (has_x11) {
#ifdef SUNSHINE_HAS_GIO
      if (desktop.find("gnome") != std::string::npos) {
        if (auto b = try_responsive(std::make_unique<GnomeMutterBackend>())) return b;
      }
#endif
      if (command_exists("xrandr")) {
        return std::make_unique<X11RandrBackend>();
      }
    }

    return std::make_unique<NullDisplayBackend>();
  }

}  // namespace platf
