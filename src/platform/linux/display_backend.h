/**
 * @file src/platform/linux/display_backend.h
 * @brief Compositor-agnostic display management abstraction for Linux.
 *
 * Isolates display enumeration, virtual-output enabling, physical-output
 * disabling/restoring, mode+scale application, and optional auto-tiling
 * control behind a uniform interface supporting GNOME (Mutter), COSMIC,
 * KDE Plasma (KWin), Hyprland, wlroots compositors, and X11.
 */
#pragma once

// standard includes
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace platf {

#ifdef SUNSHINE_HAS_GNOME_BLACKOUT
  int run_gnome_blackout(int argc, char *argv[]);
#endif

  struct OutputLayoutEntry {
    std::string name;
    std::string vendor;
    std::string product;
    std::string serial;
    std::string mode_id;
    int x {0};
    int y {0};
    int width {0};
    int height {0};
    int refresh_mhz {0};
    double scale {1.0};
    uint32_t transform {0};
    bool primary {false};
    bool enabled {false};
    bool is_evdi {false};
  };

  struct CompositorLayout {
    int evdi_offset_x {0};
    int evdi_offset_y {0};
    int total_width {0};
    int total_height {0};
    std::string evdi_output_name;
    int evdi_current_width {0};
    int evdi_current_height {0};
    double evdi_scale {1.0};
    bool evdi_enabled {false};
    std::vector<OutputLayoutEntry> other_enabled_outputs;
    std::vector<OutputLayoutEntry> other_disabled_outputs;
  };

  /**
   * @brief Returns true if an output matches Apollo's EVDI EDID identity
   *        ("APOLLO VDISP" or mode-keyed "APV..." from vendor "APL"/"ARL"/"Arlotto").
   */
  bool is_apollo_evdi_identity(std::string_view vendor,
                               std::string_view product,
                               std::string_view raw_block = {});

  class DisplayBackend {
  public:
    virtual ~DisplayBackend() = default;

    /// Human-readable backend name (e.g. "gnome-mutter", "cosmic", "kde-kscreen").
    virtual std::string name() const = 0;

    /// Query current compositor output layout and locate the EVDI head.
    virtual bool query_layout(CompositorLayout &out) = 0;

    /// Read the current scale factor of `output_name`.
    virtual std::optional<double> read_output_scale(const std::string &output_name) = 0;

    /// Compositor responsiveness probes before mutating display topology.
    virtual bool is_responsive(int timeout_ms = 1500) = 0;
    virtual bool is_apply_responsive(int timeout_ms = 1500) = 0;

    /// Force-enable the EVDI output if the compositor persisted it disabled.
    virtual bool ensure_output_enabled(const std::string &output_name) = 0;

    /// Apply mode + scale atomically (or as cleanly as the compositor supports).
    virtual bool apply_mode_and_scale(const std::string &output_name,
                                      int width,
                                      int height,
                                      int refresh_hz,
                                      double scale) = 0;

    /**
     * @brief Isolate the EVDI head (ensure EVDI is enabled at the requested
     *        mode+scale and disable `physicals_to_disable`).
     * @param abort_requested Checked between multi-step operations if applicable.
     * @param inline_rollback_done Set true if this call already rolled back any
     *                             partial disables (so teardown restore can skip).
     */
    virtual bool isolate_evdi_and_apply(const std::string &evdi_name,
                                        int width,
                                        int height,
                                        int refresh_hz,
                                        double scale,
                                        const std::vector<OutputLayoutEntry> &physicals_to_disable,
                                        const std::atomic<bool> &abort_requested,
                                        bool &inline_rollback_done) = 0;

    /// Wait for the EVDI output to leave the compositor's render path if needed.
    virtual bool wait_evdi_unplugged_for_restore(int timeout_ms) = 0;

    /// Re-enable `targets` with their saved modes, positions, scales, and transforms.
    virtual bool restore_outputs(const std::vector<OutputLayoutEntry> &targets) = 0;

    /// Verify all `targets` report enabled in compositor state.
    virtual bool verify_outputs_enabled(const std::vector<OutputLayoutEntry> &targets, int timeout_ms = 3000) = 0;

    /// True if compositor lock contention can require `systemctl --user restart` fallback.
    virtual bool needs_systemd_restart_fallback() const {
      return false;
    }

    /// Optional auto-tiling toggle hooks (used by COSMIC / tiling extensions).
    virtual bool supports_tiling_toggle() const {
      return false;
    }

    virtual bool disable_tiling() {
      return false;
    }

    virtual bool restore_tiling() {
      return false;
    }

    virtual bool has_pending_tiling_restore() const {
      return false;
    }
  };

  /**
   * @brief Detect the active Linux desktop environment / compositor and
   *        construct the matching DisplayBackend. Never returns nullptr.
   */
  std::unique_ptr<DisplayBackend> create_display_backend();

}  // namespace platf
