/**
 * @file src/platform/linux/virtual_display.cpp
 * @brief Virtual display implementation for Linux using EVDI.
 *
 * Provides virtual display support on Linux using EVDI (Extensible Virtual
 * Display Interface) for creating real DRM virtual displays independent of
 * physical monitors across Wayland compositors and X11.
 */

// standard includes
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

// platform includes
#include <cerrno>
#include <chrono>
#include <ctime>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

// local includes
#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
  #include "display_backend.h"
  #include "gnome_screencast.h"
#endif
#include "misc.h"
#include "src/config.h"
#include "src/logging.h"
#include "virtual_display.h"

using namespace std::literals;
namespace fs = std::filesystem;

namespace VDISPLAY {

  // DRM fourcc constants (little-endian)
  constexpr uint32_t kDrmFormatXRGB8888 = 0x34325258u;  // 'XR24' -> memory BGRX
  constexpr uint32_t kDrmFormatXBGR8888 = 0x34324258u;  // 'XB24' -> memory RGBX
  constexpr uint32_t kDrmFormatARGB8888 = 0x34325241u;  // 'AR24' -> memory BGRA
  constexpr uint32_t kDrmFormatABGR8888 = 0x34324241u;  // 'AB24' -> memory RGBA

  inline bool is_xbgr_memory_order(uint32_t fmt) {
    return fmt == kDrmFormatXBGR8888 || fmt == kDrmFormatABGR8888;
  }

  // ============================================================================
  // EVDI Types and Function Pointers (loaded dynamically)
  // ============================================================================

  struct evdi_lib_version {
    int version_major;
    int version_minor;
    int version_patchlevel;
  };

  struct evdi_device_context;
  typedef struct evdi_device_context *evdi_handle;

  enum evdi_device_status {
    EVDI_AVAILABLE,
    EVDI_UNRECOGNIZED,
    EVDI_NOT_PRESENT
  };

  struct evdi_mode {
    int width;
    int height;
    int refresh_rate;
    int bits_per_pixel;
    unsigned int pixel_format;
  };

  struct evdi_rect {
    int x1, y1, x2, y2;
  };

  struct evdi_buffer {
    int id;
    void *buffer;
    int width;
    int height;
    int stride;
    struct evdi_rect *rects;
    int rect_count;
  };

  struct evdi_cursor_set {
    int32_t hot_x;
    int32_t hot_y;
    uint32_t width;
    uint32_t height;
    uint8_t enabled;
    uint32_t buffer_length;
    uint32_t *buffer;
    uint32_t pixel_format;
    uint32_t stride;
  };

  struct evdi_cursor_move {
    int32_t x;
    int32_t y;
  };

  struct evdi_ddcci_data {
    uint16_t address;
    uint16_t flags;
    uint32_t buffer_length;
    uint8_t *buffer;
  };

  struct evdi_event_context {
    void (*dpms_handler)(int dpms_mode, void *user_data);
    void (*mode_changed_handler)(struct evdi_mode mode, void *user_data);
    void (*update_ready_handler)(int buffer_to_be_updated, void *user_data);
    void (*crtc_state_handler)(int state, void *user_data);
    void (*cursor_set_handler)(struct evdi_cursor_set cursor_set, void *user_data);
    void (*cursor_move_handler)(struct evdi_cursor_move cursor_move, void *user_data);
    void (*ddcci_data_handler)(struct evdi_ddcci_data ddcci_data, void *user_data);
    void *user_data;
  };

  typedef evdi_device_status (*fn_evdi_check_device)(int device);
  typedef evdi_handle (*fn_evdi_open)(int device);
  typedef int (*fn_evdi_add_device)(void);
  typedef void (*fn_evdi_close)(evdi_handle handle);
  typedef void (*fn_evdi_connect)(evdi_handle handle, const unsigned char *edid,
                                   const unsigned int edid_length,
                                   const uint32_t sku_area_limit);
  typedef void (*fn_evdi_disconnect)(evdi_handle handle);
  typedef void (*fn_evdi_grab_pixels)(evdi_handle handle, struct evdi_rect *rects, int *num_rects);
  typedef void (*fn_evdi_register_buffer)(evdi_handle handle, struct evdi_buffer buffer);
  typedef void (*fn_evdi_unregister_buffer)(evdi_handle handle, int bufferId);
  typedef bool (*fn_evdi_request_update)(evdi_handle handle, int bufferId);
  typedef void (*fn_evdi_handle_events)(evdi_handle handle, struct evdi_event_context *evtctx);
  typedef int (*fn_evdi_get_event_ready)(evdi_handle handle);
  typedef void (*fn_evdi_get_lib_version)(struct evdi_lib_version *version);
  typedef void (*fn_evdi_enable_cursor_events)(evdi_handle handle, bool enable);

  static struct {
    void *lib_handle;
    fn_evdi_check_device check_device;
    fn_evdi_open open;
    fn_evdi_add_device add_device;
    fn_evdi_close close;
    fn_evdi_connect connect;
    fn_evdi_disconnect disconnect;
    fn_evdi_grab_pixels grab_pixels;
    fn_evdi_register_buffer register_buffer;
    fn_evdi_unregister_buffer unregister_buffer;
    fn_evdi_request_update request_update;
    fn_evdi_handle_events handle_events;
    fn_evdi_get_event_ready get_event_ready;
    fn_evdi_get_lib_version get_lib_version;
    fn_evdi_enable_cursor_events enable_cursor_events;
    bool loaded;
  } evdi = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
            nullptr, false};

  // ============================================================================
  // Global State
  // ============================================================================

  static std::mutex vdisplay_mutex;
  static DRIVER_STATUS driver_status = DRIVER_STATUS::UNKNOWN;
  static std::atomic<bool> watchdog_running {false};
  static std::thread watchdog_thread;
  static bool evdi_available = false;

  struct VirtualDisplayInfo {
    std::string name;
    std::string guid_str;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    int scanout_width {0};
    int scanout_height {0};
    int device_index;
    evdi_handle handle;
    int drm_fd;
    bool active;
    bool using_evdi;
#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
    std::shared_ptr<platf::gnome_screencast_t> screencast;
#endif

    bool can_capture() const {
#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
      return using_evdi || screencast;
#else
      return using_evdi;
#endif
    }
  };

  static std::map<std::string, VirtualDisplayInfo> virtual_displays;

  struct CaptureState {
    std::vector<uint8_t> buffer;
    std::vector<evdi_rect> dirty_rects;
    int buffer_id;
    int width;
    int height;
    int stride;
    std::atomic<bool> update_ready;
    bool update_pending {false};
    bool cursor_dirty {false};
    bool has_cached_frame {false};
    bool registered {true};
    std::atomic<bool> mode_ready;
    std::atomic<int> mode_width;
    std::atomic<int> mode_height;
    std::atomic<uint32_t> mode_pixel_format;
    std::mutex grab_mutex;

    std::mutex cursor_mutex;
    std::vector<uint8_t> cursor_pixels;
    int cursor_width;
    int cursor_height;
    int cursor_hot_x;
    int cursor_hot_y;
    uint32_t cursor_pixel_format;
    std::atomic<int> cursor_pos_x;
    std::atomic<int> cursor_pos_y;
    std::atomic<bool> cursor_enabled;

    CaptureState():
        buffer_id(0),
        width(0),
        height(0),
        stride(0),
        update_ready(false),
        mode_ready(false),
        mode_width(0),
        mode_height(0),
        mode_pixel_format(0),
        cursor_width(0),
        cursor_height(0),
        cursor_hot_x(0),
        cursor_hot_y(0),
        cursor_pixel_format(kDrmFormatARGB8888),
        cursor_pos_x(0),
        cursor_pos_y(0),
        cursor_enabled(false) {
    }
  };

  static std::map<std::string, std::shared_ptr<CaptureState>> capture_states;

  struct SharedEvdiState {
    int device_index {-1};
    evdi_handle handle {nullptr};
    int drm_fd {-1};
    int refcount {0};
  };
  static SharedEvdiState shared_evdi;

  // ============================================================================
  // EVDI Library Loading & Module Checks
  // ============================================================================

  static bool load_evdi_library() {
    if (evdi.loaded) {
      return true;
    }

    const char *lib_names[] = {
      "libevdi.so.1",
      "libevdi.so",
      "/usr/lib/libevdi.so.1",
      "/usr/lib/libevdi.so",
      "/usr/lib64/libevdi.so.1",
      "/usr/lib64/libevdi.so",
      "/usr/lib/x86_64-linux-gnu/libevdi.so.1",
      "/usr/lib/x86_64-linux-gnu/libevdi.so",
      "/usr/local/lib/libevdi.so.1",
      "/usr/local/lib/libevdi.so"
    };

    for (const auto &lib_name : lib_names) {
      evdi.lib_handle = dlopen(lib_name, RTLD_NOW);
      if (evdi.lib_handle) {
        BOOST_LOG(info) << "[VDISPLAY] Loaded EVDI library: " << lib_name;
        break;
      }
    }

    if (!evdi.lib_handle) {
      BOOST_LOG(warning) << "[VDISPLAY] Could not load libevdi.so: " << dlerror();
      BOOST_LOG(warning) << "[VDISPLAY] Virtual display will use passthrough mode.";
      return false;
    }

    #define LOAD_EVDI_FUNC(name) \
      evdi.name = (fn_evdi_##name) dlsym(evdi.lib_handle, "evdi_" #name); \
      if (!evdi.name) { \
        BOOST_LOG(error) << "[VDISPLAY] Failed to load evdi_" #name; \
        dlclose(evdi.lib_handle); \
        evdi.lib_handle = nullptr; \
        return false; \
      }

    LOAD_EVDI_FUNC(check_device);
    LOAD_EVDI_FUNC(open);
    LOAD_EVDI_FUNC(add_device);
    LOAD_EVDI_FUNC(close);
    LOAD_EVDI_FUNC(connect);
    LOAD_EVDI_FUNC(disconnect);
    LOAD_EVDI_FUNC(grab_pixels);
    LOAD_EVDI_FUNC(register_buffer);
    LOAD_EVDI_FUNC(unregister_buffer);
    LOAD_EVDI_FUNC(request_update);
    LOAD_EVDI_FUNC(handle_events);
    LOAD_EVDI_FUNC(get_event_ready);
    LOAD_EVDI_FUNC(get_lib_version);
    evdi.enable_cursor_events = (fn_evdi_enable_cursor_events) dlsym(evdi.lib_handle, "evdi_enable_cursor_events");

    #undef LOAD_EVDI_FUNC

    evdi_lib_version version {};
    evdi.get_lib_version(&version);
    BOOST_LOG(info) << "[VDISPLAY] EVDI library version: "
                    << version.version_major << "."
                    << version.version_minor << "."
                    << version.version_patchlevel;

    evdi.loaded = true;
    return true;
  }

  static void unload_evdi_library() {
    if (evdi.lib_handle) {
      dlclose(evdi.lib_handle);
      evdi.lib_handle = nullptr;
    }
    evdi.loaded = false;
  }

  static bool check_evdi_module_loaded() {
    std::ifstream modules("/proc/modules");
    std::string line;
    while (std::getline(modules, line)) {
      if (line.find("evdi") != std::string::npos) {
        BOOST_LOG(info) << "[VDISPLAY] EVDI kernel module is loaded.";
        return true;
      }
    }

    if (fs::exists("/sys/module/evdi")) {
      BOOST_LOG(info) << "[VDISPLAY] EVDI kernel module detected via sysfs.";
      return true;
    }

    BOOST_LOG(warning) << "[VDISPLAY] EVDI kernel module is not loaded. Try: sudo modprobe evdi";
    return false;
  }

  static std::string generate_display_name(const uuid_util::uuid_t &guid) {
    return "VIRTUAL-" + guid.string().substr(0, 8);
  }

  static int find_available_evdi_device(int exclude_slot = -1) {
    for (int i = 0; i < 16; i++) {
      if (i == exclude_slot) continue;
      if (evdi.check_device(i) == EVDI_AVAILABLE) {
        return i;
      }
    }

    int result = evdi.add_device();
    if (result <= 0) {
      BOOST_LOG(warning) << "[VDISPLAY] evdi_add_device returned " << result;
      return -1;
    }
    for (int retry = 0; retry < 40; retry++) {
      for (int i = 0; i < 16; i++) {
        if (i == exclude_slot) continue;
        if (evdi.check_device(i) == EVDI_AVAILABLE) {
          BOOST_LOG(info) << "[VDISPLAY] Added new EVDI device at slot " << i;
          return i;
        }
      }
      std::this_thread::sleep_for(50ms);
    }
    BOOST_LOG(warning) << "[VDISPLAY] add_device succeeded but no slot became EVDI_AVAILABLE within 2s";
    return -1;
  }

  static void calculate_edid_checksum(unsigned char *edid, size_t block_size = 128) {
    uint8_t checksum = 0;
    for (size_t i = 0; i < block_size - 1; i++) {
      checksum += edid[i];
    }
    edid[block_size - 1] = static_cast<uint8_t>(256 - checksum);
  }

  static void create_detailed_timing_descriptor(unsigned char *dtd, uint32_t width, uint32_t height, uint32_t refresh_rate) {
    if (refresh_rate == 0) {
      refresh_rate = 60;
    }

    uint32_t h_blank = 80;
    uint32_t v_blank = 32;
    uint32_t h_front = 8;
    uint32_t h_sync = 32;
    uint32_t v_front = 3;
    uint32_t v_sync = 8;
    uint32_t pixel_clock_khz = 0;

    if (width == 3840 && height == 2160 && refresh_rate == 60) {
      h_blank = 560; v_blank = 90; h_front = 176; h_sync = 88; v_front = 8; v_sync = 10;
      pixel_clock_khz = 533250;
    } else if (width == 2560 && height == 1440 && refresh_rate == 60) {
      h_blank = 160; v_blank = 44; h_front = 48; h_sync = 32; v_front = 3; v_sync = 5;
      pixel_clock_khz = 241500;
    } else if (width == 1920 && height == 1080 && refresh_rate == 60) {
      h_blank = 280; v_blank = 45; h_front = 88; h_sync = 44; v_front = 4; v_sync = 5;
      pixel_clock_khz = 148500;
    } else if (width == 1280 && height == 720 && refresh_rate == 60) {
      h_blank = 370; v_blank = 30; h_front = 110; h_sync = 40; v_front = 5; v_sync = 5;
      pixel_clock_khz = 74250;
    } else {
      const uint64_t h_total = width + h_blank;
      const uint64_t v_total = height + v_blank;
      uint64_t pclk_khz = (h_total * v_total * refresh_rate) / 1000;
      // DTD pixel clock field is 16-bit in 10kHz units (max 655350 kHz).
      if (pclk_khz > 655350) {
        pclk_khz = 655350;
      } else if (pclk_khz < 1000) {
        pclk_khz = 1000;
      }
      pixel_clock_khz = static_cast<uint32_t>(pclk_khz);
    }

    uint32_t h_active = width;
    uint32_t v_active = height;
    uint16_t pixel_clock = static_cast<uint16_t>(pixel_clock_khz / 10);

    dtd[0] = pixel_clock & 0xFF;
    dtd[1] = (pixel_clock >> 8) & 0xFF;

    dtd[2] = h_active & 0xFF;
    dtd[3] = h_blank & 0xFF;
    dtd[4] = ((h_active >> 8) & 0x0F) << 4 | ((h_blank >> 8) & 0x0F);

    dtd[5] = v_active & 0xFF;
    dtd[6] = v_blank & 0xFF;
    dtd[7] = ((v_active >> 8) & 0x0F) << 4 | ((v_blank >> 8) & 0x0F);

    dtd[8] = h_front & 0xFF;
    dtd[9] = h_sync & 0xFF;
    dtd[10] = ((v_front & 0x0F) << 4) | (v_sync & 0x0F);
    dtd[11] = (((h_front >> 8) & 0x03) << 6) | (((h_sync >> 8) & 0x03) << 4) |
              (((v_front >> 4) & 0x03) << 2) | ((v_sync >> 4) & 0x03);

    uint32_t h_size_mm = (width * 600) / 3840;
    uint32_t v_size_mm = (height * 340) / 2160;
    dtd[12] = h_size_mm & 0xFF;
    dtd[13] = v_size_mm & 0xFF;
    dtd[14] = ((h_size_mm >> 8) & 0x0F) << 4 | ((v_size_mm >> 8) & 0x0F);

    dtd[15] = 0;
    dtd[16] = 0;
    dtd[17] = 0x1E;
  }

  static std::pair<uint32_t, uint32_t> cap_to_displayable(uint32_t w, uint32_t h) {
    if (w <= 4095 && h <= 4095) {
      return {w, h};
    }
    static const std::pair<uint32_t, uint32_t> standards[] = {
      {3840, 2160},
      {3440, 1440},
      {2560, 1440},
      {2560, 1080},
      {1920, 1200},
      {1920, 1080},
      {1680, 1050},
      {1280, 720},
    };
    const double aspect = static_cast<double>(w) / static_cast<double>(h);
    double best_diff = std::numeric_limits<double>::max();
    std::pair<uint32_t, uint32_t> best = {3840, 2160};
    for (const auto &s : standards) {
      double s_aspect = static_cast<double>(s.first) / static_cast<double>(s.second);
      double diff = std::abs(s_aspect - aspect);
      if (diff < best_diff) {
        best_diff = diff;
        best = s;
      }
    }
    return best;
  }

  static void emit_displayid_extension_block(unsigned char *block128,
                                             uint32_t width,
                                             uint32_t height,
                                             uint32_t refresh_hz) {
    if (refresh_hz == 0) {
      refresh_hz = 60;
    }
    std::memset(block128, 0, 128);

    block128[0] = 0x70;  // DisplayID extension tag
    block128[1] = 0x13;  // version 1.3
    block128[2] = 23;    // bytes in section
    block128[3] = 0x03;  // desktop productivity display
    block128[4] = 0x00;  // extension count

    block128[5] = 0x03;  // Type I Detailed Timings tag
    block128[6] = 0x00;  // revision
    block128[7] = 20;    // payload bytes

    const uint32_t h_blank = 80;
    const uint32_t h_front = 8;
    const uint32_t h_sync = 32;
    const uint32_t v_blank = 32;
    const uint32_t v_front = 3;
    const uint32_t v_sync = 8;
    const uint32_t h_total = width + h_blank;
    const uint32_t v_total = height + v_blank;
    const uint64_t pixel_clock_hz = static_cast<uint64_t>(h_total) * v_total * refresh_hz;
    const uint32_t pixel_clock_10khz = static_cast<uint32_t>(pixel_clock_hz / 10000);

    block128[8] = pixel_clock_10khz & 0xFF;
    block128[9] = (pixel_clock_10khz >> 8) & 0xFF;
    block128[10] = (pixel_clock_10khz >> 16) & 0xFF;
    block128[11] = 0x80;  // preferred timing

    auto le16m1 = [](unsigned char *out, uint32_t v) {
      const uint16_t enc = static_cast<uint16_t>(v - 1);
      out[0] = enc & 0xFF;
      out[1] = (enc >> 8) & 0xFF;
    };
    le16m1(&block128[12], width);
    le16m1(&block128[14], h_blank);
    le16m1(&block128[16], h_front);
    le16m1(&block128[18], h_sync);
    le16m1(&block128[20], height);
    le16m1(&block128[22], v_blank);
    le16m1(&block128[24], v_front);
    le16m1(&block128[26], v_sync);

    uint8_t did_sum = 0;
    for (int i = 1; i <= 27; i++) did_sum += block128[i];
    block128[28] = static_cast<uint8_t>(0x100 - did_sum);

    uint8_t ext_sum = 0;
    for (int i = 0; i <= 126; i++) ext_sum += block128[i];
    block128[127] = static_cast<uint8_t>(0x100 - ext_sum);
  }

  static unsigned char *generate_edid_for_resolution(uint32_t width, uint32_t height, uint32_t refresh_rate,
                                                     uint32_t original_width = 0, uint32_t original_height = 0) {
    static unsigned char edid[384];
    std::memset(edid, 0, sizeof(edid));

    edid[0] = 0x00;
    edid[1] = 0xFF; edid[2] = 0xFF; edid[3] = 0xFF;
    edid[4] = 0xFF; edid[5] = 0xFF; edid[6] = 0xFF;
    edid[7] = 0x00;

    // Manufacturer ID: "APL"
    edid[8] = 0x06; edid[9] = 0x4C;
    // Product code
    edid[10] = 0x01; edid[11] = 0x00;
    // Serial number
    edid[12] = 0x01; edid[13] = 0x00; edid[14] = 0x00; edid[15] = 0x00;
    // Week/Year
    edid[16] = 0x01; edid[17] = 0x22;
    // EDID 1.4
    edid[18] = 0x01; edid[19] = 0x04;
    // Digital DisplayPort 8-bit
    edid[20] = 0xB5;
    // Size cm
    edid[21] = 60;
    edid[22] = 34;
    // Gamma 2.2
    edid[23] = 0x78;
    // Features
    edid[24] = 0x3A;

    // Chromaticity
    edid[25] = 0xFC; edid[26] = 0x81; edid[27] = 0xA4; edid[28] = 0x55;
    edid[29] = 0x4D; edid[30] = 0x9D; edid[31] = 0x25; edid[32] = 0x12;
    edid[33] = 0x50; edid[34] = 0x54;

    // Established timings
    edid[35] = 0x21; edid[36] = 0x08; edid[37] = 0x00;

    // Standard timings
    edid[38] = 0xD1; edid[39] = 0xC0;
    edid[40] = 0xB3; edid[41] = 0x00;
    edid[42] = 0xA9; edid[43] = 0xC0;
    edid[44] = 0x81; edid[45] = 0x80;
    edid[46] = 0x81; edid[47] = 0xC0;
    edid[48] = 0x01; edid[49] = 0x01;
    edid[50] = 0x01; edid[51] = 0x01;
    edid[52] = 0x01; edid[53] = 0x01;

    // Detailed Timing Descriptor 1 (preferred timing)
    create_detailed_timing_descriptor(&edid[54], width, height, refresh_rate);

    // Descriptor 2: Display name keyed by mode so compositors treat different
    // resolutions/rates as distinct monitor configs instead of applying stale layouts.
    edid[72] = 0x00; edid[73] = 0x00; edid[74] = 0x00; edid[75] = 0xFC; edid[76] = 0x00;
    const auto mode_id =
      (static_cast<unsigned long long>((original_width ? original_width : width) & 0x1fff) << 23) |
      (static_cast<unsigned long long>((original_height ? original_height : height) & 0x1fff) << 10) |
      (refresh_rate & 0x3ff);
    char name[13];
    std::snprintf(name, sizeof(name), "APV%09llX", mode_id);
    std::memcpy(edid + 77, name, 12);
    edid[89] = '\n';

    // Descriptor 3: Display range limits (supports up to 240Hz / 1200 MHz pixel clock)
    edid[90] = 0x00; edid[91] = 0x00; edid[92] = 0x00; edid[93] = 0xFD; edid[94] = 0x00;
    edid[95] = 0x18;  // Min V: 24 Hz
    edid[96] = 0xF0;  // Max V: 240 Hz
    edid[97] = 0x0F;  // Min H: 15 kHz
    edid[98] = 0xFF;  // Max H: 255 kHz
    edid[99] = 0x78;  // Max pixel clock: 1200 MHz
    edid[100] = 0x00;
    edid[101] = 0x0A;
    for (int i = 102; i < 108; i++) edid[i] = 0x20;

    // Descriptor 4: Dummy
    edid[108] = 0x00; edid[109] = 0x00; edid[110] = 0x00; edid[111] = 0x10; edid[112] = 0x00;
    for (int i = 113; i < 126; i++) edid[i] = 0x20;

    bool needs_extension = (width > 1920 || height > 1080);
    bool needs_displayid = (original_width > 0 && original_height > 0 &&
                            (original_width != width || original_height != height));
    uint8_t ext_count = 0;
    if (needs_extension) ext_count++;
    if (needs_displayid) ext_count++;
    edid[126] = ext_count;

    calculate_edid_checksum(edid, 128);

    if (needs_extension) {
      edid[128] = 0x02;
      edid[129] = 0x03;
      edid[130] = 0x18;
      edid[131] = 0x72;

      edid[132] = 0x47;
      edid[133] = 0x90;
      edid[134] = 0x04;
      edid[135] = 0x03;
      edid[136] = 0x5F;
      edid[137] = 0x60;
      edid[138] = 0x61;
      edid[139] = 0x65;

      edid[140] = 0x67;
      edid[141] = 0x03;
      edid[142] = 0x0C;
      edid[143] = 0x00;
      edid[144] = 0x10;
      edid[145] = 0x00;
      edid[146] = 0x00;
      edid[147] = 0x78;

      if (width >= 3840) {
        create_detailed_timing_descriptor(&edid[152], 3840, 2160, 60);
      }

      calculate_edid_checksum(&edid[128], 128);
    }

    if (needs_displayid) {
      emit_displayid_extension_block(&edid[256], original_width, original_height, refresh_rate);
    }

    return edid;
  }

  static unsigned int edid_size_for(uint32_t edid_width, uint32_t edid_height,
                                    uint32_t original_width, uint32_t original_height) {
    unsigned int size = (edid_width > 1920 || edid_height > 1080) ? 256 : 128;
    if (original_width > 0 && original_height > 0 &&
        (original_width != edid_width || original_height != edid_height)) {
      size = 384;
    }
    return size;
  }

  static bool evdi_devices_held_by_other_process() {
    std::vector<std::string> evdi_paths;
    std::error_code ec;
    for (auto &entry : fs::directory_iterator("/sys/class/drm", ec)) {
      if (ec) break;
      const std::string name = entry.path().filename().string();
      if (name.rfind("card", 0) != 0) continue;
      if (name.find('-') != std::string::npos) continue;
      fs::path driver_link = entry.path() / "device" / "driver";
      std::error_code rl_ec;
      fs::path driver_target = fs::read_symlink(driver_link, rl_ec);
      if (rl_ec) continue;
      if (driver_target.filename().string() != "evdi") continue;
      evdi_paths.emplace_back("/dev/dri/" + name);
    }
    if (evdi_paths.empty()) return false;

    const pid_t self = ::getpid();
    for (auto &proc_entry : fs::directory_iterator("/proc", ec)) {
      if (ec) break;
      const std::string pid_name = proc_entry.path().filename().string();
      if (pid_name.empty() || !std::isdigit(static_cast<unsigned char>(pid_name[0]))) {
        continue;
      }
      pid_t pid = 0;
      try {
        pid = std::stoi(pid_name);
      } catch (...) {
        continue;
      }
      if (pid <= 0 || pid == self) continue;
      std::error_code fd_ec;
      auto fd_iter = fs::directory_iterator(proc_entry.path() / "fd", fd_ec);
      if (fd_ec) continue;
      for (auto &fd_entry : fd_iter) {
        std::error_code link_ec;
        fs::path target = fs::read_symlink(fd_entry.path(), link_ec);
        if (link_ec) continue;
        const std::string target_str = target.string();
        for (const auto &p : evdi_paths) {
          if (target_str == p) {
            BOOST_LOG(info) << "[VDISPLAY] EVDI device " << p
                            << " is held open by pid " << pid
                            << " — preserving it (skipping remove_all)";
            return true;
          }
        }
      }
    }
    return false;
  }

  // ============================================================================
  // Public API Implementation
  // ============================================================================

  bool isEvdiAvailable() {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);
    if (driver_status == DRIVER_STATUS::OK) {
      return evdi_available;
    }
    if (!load_evdi_library()) {
      return false;
    }
    return check_evdi_module_loaded();
  }

  DRIVER_STATUS openVDisplayDevice() {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);

    if (driver_status == DRIVER_STATUS::OK) {
      return driver_status;
    }

    BOOST_LOG(info) << "[VDISPLAY] Initializing Linux virtual display driver...";

    evdi_available = load_evdi_library();

    if (evdi_available && !check_evdi_module_loaded()) {
      BOOST_LOG(warning) << "[VDISPLAY] EVDI library loaded but kernel module not available.";
      BOOST_LOG(warning) << "[VDISPLAY] Falling back to passthrough mode.";
      evdi_available = false;
    }

    if (evdi_available) {
      BOOST_LOG(info) << "[VDISPLAY] EVDI available - real virtual displays supported!";
      if (evdi_devices_held_by_other_process()) {
        BOOST_LOG(info) << "[VDISPLAY] Skipping remove_all: compositor still holds an EVDI device open.";
      } else if (FILE *f = std::fopen("/sys/devices/evdi/remove_all", "w")) {
        std::fputc('1', f);
        std::fclose(f);
        BOOST_LOG(info) << "[VDISPLAY] Cleared leftover EVDI slots via remove_all";
      } else {
        BOOST_LOG(warning) << "[VDISPLAY] Couldn't write /sys/devices/evdi/remove_all "
                              "(permissions?) — EVDI slots may accumulate";
      }
    } else {
      BOOST_LOG(warning) << "[VDISPLAY] EVDI not available - using passthrough mode.";
    }

    driver_status = DRIVER_STATUS::OK;
    BOOST_LOG(info) << "[VDISPLAY] Linux virtual display driver initialized successfully.";
    return driver_status;
  }

  void closeVDisplayDevice() {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);

    BOOST_LOG(info) << "[VDISPLAY] Closing Linux virtual display driver...";

    watchdog_running = false;
    if (watchdog_thread.joinable()) {
      watchdog_thread.join();
    }

#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
    for (auto &[_, display] : virtual_displays) {
      if (display.screencast) {
        display.screencast->stop();
      }
    }
#endif
    virtual_displays.clear();
    capture_states.clear();

    if (shared_evdi.handle) {
      if (evdi.disconnect) evdi.disconnect(shared_evdi.handle);
      if (evdi.close) evdi.close(shared_evdi.handle);
    }
    if (shared_evdi.drm_fd >= 0) {
      ::close(shared_evdi.drm_fd);
    }
    shared_evdi = {-1, nullptr, -1, 0};

    unload_evdi_library();

    driver_status = DRIVER_STATUS::UNKNOWN;
    BOOST_LOG(info) << "[VDISPLAY] Linux virtual display driver closed.";
  }

  int disconnectAllEvdiMonitors() {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);
    int count = 0;
    for (auto &[guid, vdinfo] : virtual_displays) {
      if (vdinfo.active && vdinfo.using_evdi && vdinfo.handle && evdi.disconnect) {
        evdi.disconnect(vdinfo.handle);
        count++;
      }
    }
    return count;
  }

  bool startPingThread(std::function<void()> failCb) {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);

    if (watchdog_running) {
      return true;
    }

    watchdog_running = true;

    watchdog_thread = std::thread([failCb = std::move(failCb)]() {
      BOOST_LOG(debug) << "[VDISPLAY] Watchdog thread started.";

      while (watchdog_running) {
        std::this_thread::sleep_for(5s);
        if (!watchdog_running) break;

        std::lock_guard<std::mutex> lock(vdisplay_mutex);
        for (const auto &[guid, vdinfo] : virtual_displays) {
          if (vdinfo.active && vdinfo.using_evdi && vdinfo.handle) {
            int ready = evdi.get_event_ready(vdinfo.handle);
            if (ready < 0) {
              BOOST_LOG(error) << "[VDISPLAY] Virtual display " << vdinfo.name << " lost!";
              if (failCb) {
                failCb();
              }
              return;
            }
          }
        }
      }

      BOOST_LOG(debug) << "[VDISPLAY] Watchdog thread stopped.";
    });

    return true;
  }

  bool setRenderAdapterByName(const std::string &adapterName) {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);
    if (adapterName.empty()) {
      return true;
    }
    BOOST_LOG(info) << "[VDISPLAY] Adapter hint: " << adapterName;
    return true;
  }

  static void attach_evdi_locked(VirtualDisplayInfo &vdinfo) {
    if (evdi_available) {
      const auto original_width = vdinfo.width;
      const auto original_height = vdinfo.height;
      const auto [width, height] = cap_to_displayable(original_width, original_height);
      const auto fps_hz = vdinfo.fps >= 1000 ? vdinfo.fps / 1000 : (vdinfo.fps ? vdinfo.fps : 60);
      if (shared_evdi.handle == nullptr) {
        int device = find_available_evdi_device();
        evdi_handle handle = nullptr;
        if (device >= 0) {
          handle = evdi.open(device);
          if (handle) {
            BOOST_LOG(info) << "[VDISPLAY] Allocated EVDI device at slot " << device;
          } else {
            BOOST_LOG(warning) << "[VDISPLAY] Failed to open EVDI device " << device;
          }
        } else {
          BOOST_LOG(warning) << "[VDISPLAY] No available EVDI device, using passthrough.";
        }
        if (handle) {
          unsigned char *edid = generate_edid_for_resolution(width, height, fps_hz,
                                                             original_width, original_height);
          unsigned int edid_size = edid_size_for(width, height, original_width, original_height);
          BOOST_LOG(info) << "[VDISPLAY] Connecting EDID " << width << "x" << height
                          << "@" << fps_hz << "Hz (" << edid_size << " bytes)";
          evdi.connect(handle, edid, edid_size, 0);
          std::string card_path = "/dev/dri/card" + std::to_string(device);
          shared_evdi.device_index = device;
          shared_evdi.handle = handle;
          shared_evdi.drm_fd = ::open(card_path.c_str(), O_RDONLY | O_CLOEXEC);
          shared_evdi.refcount = 1;
        }
      } else if (shared_evdi.refcount == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        unsigned char *edid = generate_edid_for_resolution(width, height, fps_hz,
                                                           original_width, original_height);
        unsigned int edid_size = edid_size_for(width, height, original_width, original_height);
        BOOST_LOG(info) << "[VDISPLAY] Reconnecting EDID " << width << "x" << height
                        << "@" << fps_hz << "Hz (new first session)";
        evdi.connect(shared_evdi.handle, edid, edid_size, 0);
        shared_evdi.refcount = 1;
      } else {
        shared_evdi.refcount++;
        BOOST_LOG(info) << "[VDISPLAY] Joining existing EVDI as viewer (refcount "
                        << shared_evdi.refcount << ")";
      }

      if (shared_evdi.handle) {
        vdinfo.device_index = shared_evdi.device_index;
        vdinfo.handle = shared_evdi.handle;
        vdinfo.drm_fd = shared_evdi.drm_fd;
        vdinfo.using_evdi = true;
      }
    }

    if (!vdinfo.using_evdi) {
      BOOST_LOG(info) << "[VDISPLAY] Using passthrough mode (no EVDI).";
    }

  }

#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
  static bool has_connected_nvidia_output() {
    const fs::path drm_class = "/sys/class/drm";
    std::error_code error;
    for (const auto &entry : fs::directory_iterator(drm_class, error)) {
      const auto name = entry.path().filename().string();
      const auto separator = name.find('-');
      if (!name.starts_with("card") || separator == std::string::npos) {
        continue;
      }
      std::string status;
      std::ifstream(entry.path() / "status") >> status;
      if (status != "connected") {
        continue;
      }
      const auto driver = fs::read_symlink(drm_class / name.substr(0, separator) / "device" / "driver", error);
      if (!error && driver.filename() == "nvidia") {
        return true;
      }
    }
    return false;
  }
#endif

  std::string createVirtualDisplay(
    const char *s_client_uid,
    const char *s_client_name,
    uint32_t width,
    uint32_t height,
    uint32_t fps,
    const uuid_util::uuid_t &guid
  ) {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);

    if (driver_status != DRIVER_STATUS::OK) {
      BOOST_LOG(error) << "[VDISPLAY] Driver not initialized.";
      return "";
    }

    std::string guid_str = guid.string();
    std::string display_name = generate_display_name(guid);
    uint32_t fps_hz = fps >= 1000 ? fps / 1000 : (fps > 0 ? fps : 60);

    const uint32_t original_width = width;
    const uint32_t original_height = height;
    auto [capped_w, capped_h] = cap_to_displayable(width, height);
    if (capped_w != width || capped_h != height) {
      BOOST_LOG(info) << "[VDISPLAY] Capping requested " << width << "x"
                      << height << " to " << capped_w << "x" << capped_h
                      << " (EDID DTD limit); DisplayID block advertises original mode.";
      width = capped_w;
      height = capped_h;
    }

    BOOST_LOG(info) << "[VDISPLAY] Creating virtual display: " << display_name
                    << " (" << width << "x" << height << "@" << fps_hz << "Hz)"
                    << " for " << (s_client_name ? s_client_name : "")
                    << " (" << (s_client_uid ? s_client_uid : "") << ")";

    VirtualDisplayInfo vdinfo;
    vdinfo.name = display_name;
    vdinfo.guid_str = guid_str;
    const bool using_displayid = (original_width != width || original_height != height);
    vdinfo.width = using_displayid ? original_width : width;
    vdinfo.height = using_displayid ? original_height : height;
    vdinfo.fps = fps;
    vdinfo.device_index = -1;
    vdinfo.handle = nullptr;
    vdinfo.drm_fd = -1;
    vdinfo.active = true;
    vdinfo.using_evdi = false;

#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
    if (shared_evdi.refcount == 0) {
      for (const auto &[_, existing] : virtual_displays) {
        if (existing.screencast) {
          vdinfo.screencast = existing.screencast;
          break;
        }
      }
    }

    bool tried_evdi = false;
    if (!vdinfo.screencast && shared_evdi.refcount == 0 &&
        platf::create_display_backend()->name() == "gnome-mutter") {
      // A Mutter-only layout can leave NVIDIA scanout running on the last
      // physical frame. Keep a KMS output for isolation and capture it via PipeWire.
      if (evdi_available && has_connected_nvidia_output()) {
        BOOST_LOG(info) << "[VDISPLAY] Using EVDI topology for connected NVIDIA outputs";
        attach_evdi_locked(vdinfo);
        tried_evdi = true;
      }
      if (!vdinfo.using_evdi) {
        vdinfo.screencast = platf::gnome_screencast_t::start_virtual(original_width, original_height, fps_hz);
      }
    }
    if (!vdinfo.screencast && !tried_evdi)
#endif
    {
      attach_evdi_locked(vdinfo);
    }

    virtual_displays[guid_str] = vdinfo;
    return display_name;
  }

  bool removeVirtualDisplay(const uuid_util::uuid_t &guid) {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);

    std::string guid_str = guid.string();
    auto it = virtual_displays.find(guid_str);
    if (it == virtual_displays.end()) {
      BOOST_LOG(warning) << "[VDISPLAY] Virtual display not found: " << guid_str;
      return false;
    }

    const auto vdinfo = it->second;
    BOOST_LOG(info) << "[VDISPLAY] Removing virtual display: " << vdinfo.name;

    auto cs_it = capture_states.find(guid_str);
    if (cs_it != capture_states.end()) {
      auto state = cs_it->second;
      std::lock_guard<std::mutex> grab_lock(state->grab_mutex);
      state->registered = false;
      if (vdinfo.handle && evdi.unregister_buffer) {
        evdi.unregister_buffer(vdinfo.handle, state->buffer_id);
      }
      capture_states.erase(cs_it);
    }

    virtual_displays.erase(it);

#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
    if (vdinfo.screencast && std::none_of(virtual_displays.begin(), virtual_displays.end(), [&](const auto &entry) {
          return entry.second.screencast == vdinfo.screencast;
        })) {
      vdinfo.screencast->stop();
    }
#endif

    if (vdinfo.using_evdi && vdinfo.handle == shared_evdi.handle) {
      shared_evdi.refcount--;
      BOOST_LOG(info) << "[VDISPLAY] Shared EVDI refcount now " << shared_evdi.refcount;
      if (shared_evdi.refcount <= 0) {
        shared_evdi.refcount = 0;
        if (shared_evdi.handle && evdi.disconnect) {
          BOOST_LOG(info) << "[VDISPLAY] All sessions ended — disconnecting EDID (keeping device open)";
          evdi.disconnect(shared_evdi.handle);
        }
      }
    }

    return true;
  }

  int changeDisplaySettings(const char *deviceName, int width, int height, int refresh_rate) {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);

    int refresh_hz = refresh_rate >= 1000 ? refresh_rate / 1000 : (refresh_rate > 0 ? refresh_rate : 60);
    const uint32_t original_width = static_cast<uint32_t>(width);
    const uint32_t original_height = static_cast<uint32_t>(height);
    auto [capped_w, capped_h] = cap_to_displayable(original_width, original_height);
    if (static_cast<int>(capped_w) != width || static_cast<int>(capped_h) != height) {
      width = static_cast<int>(capped_w);
      height = static_cast<int>(capped_h);
    }

    const bool using_displayid =
      (static_cast<uint32_t>(width) != original_width ||
       static_cast<uint32_t>(height) != original_height);
    const uint32_t vdinfo_w = using_displayid ? original_width : static_cast<uint32_t>(width);
    const uint32_t vdinfo_h = using_displayid ? original_height : static_cast<uint32_t>(height);

    for (auto &[guid, vdinfo] : virtual_displays) {
      if (vdinfo.name == deviceName) {
        if (vdinfo.width == vdinfo_w && vdinfo.height == vdinfo_h &&
            vdinfo.fps == static_cast<uint32_t>(refresh_rate)) {
          return 0;
        }
        vdinfo.width = vdinfo_w;
        vdinfo.height = vdinfo_h;
        vdinfo.fps = static_cast<uint32_t>(refresh_rate);
        vdinfo.scanout_width = 0;
        vdinfo.scanout_height = 0;

        if (vdinfo.using_evdi && vdinfo.handle) {
          evdi.disconnect(vdinfo.handle);
          unsigned char *edid = generate_edid_for_resolution(width, height, refresh_hz,
                                                             original_width, original_height);
          unsigned int edid_size = edid_size_for(static_cast<uint32_t>(width),
                                                 static_cast<uint32_t>(height),
                                                 original_width, original_height);
          BOOST_LOG(info) << "[VDISPLAY] Reconnecting with " << edid_size << "-byte EDID for "
                          << width << "x" << height << "@" << refresh_hz << "Hz";
          evdi.connect(vdinfo.handle, edid, edid_size, 0);
        }
        return 0;
      }
    }

    return 0;
  }

  int changeDisplaySettings2(const char *deviceName, int width, int height, int refresh_rate, bool bApplyIsolated) {
    if (bApplyIsolated) {
      BOOST_LOG(debug) << "[VDISPLAY] Isolated mode is handled by evdi_grab / display backend.";
    }
    return changeDisplaySettings(deviceName, width, height, refresh_rate);
  }

  std::string getPrimaryDisplay() {
    try {
      for (const auto &entry : fs::directory_iterator("/dev/dri")) {
        const auto &path = entry.path();
        std::string filename = path.filename().string();
        if (filename.find("card") == 0 && filename.find("render") == std::string::npos) {
          int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
          if (fd >= 0) {
            drmModeRes *res = drmModeGetResources(fd);
            if (res) {
              for (int i = 0; i < res->count_connectors; i++) {
                drmModeConnector *conn = drmModeGetConnector(fd, res->connectors[i]);
                if (conn && conn->connection == DRM_MODE_CONNECTED) {
                  std::string name = "HDMI-A-" + std::to_string(conn->connector_type_id);
                  drmModeFreeConnector(conn);
                  drmModeFreeResources(res);
                  ::close(fd);
                  return name;
                }
                if (conn) drmModeFreeConnector(conn);
              }
              drmModeFreeResources(res);
            }
            ::close(fd);
          }
        }
      }
    } catch (...) {}
    return "";
  }

  bool setPrimaryDisplay(const char * /*primaryDeviceName*/) {
    return true;
  }

  bool getDisplayHDRByName(const char * /*displayName*/) {
    return false;
  }

  bool setDisplayHDRByName(const char * /*displayName*/, bool /*enableAdvancedColor*/) {
    return false;
  }

  std::vector<std::string> matchDisplay(const std::string &sMatch) {
    std::vector<std::string> matches;
    std::lock_guard<std::mutex> lock(vdisplay_mutex);
    for (const auto &[guid, vdinfo] : virtual_displays) {
      if (vdinfo.active && vdinfo.name.find(sMatch) != std::string::npos) {
        matches.push_back(vdinfo.name);
      }
    }
    return matches;
  }

  bool isCapturableVirtualDisplay(const std::string &displayName) {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);
    for (const auto &[guid, vdinfo] : virtual_displays) {
      if (vdinfo.name == displayName && vdinfo.can_capture()) {
        return true;
      }
    }
    return false;
  }

#ifdef SUNSHINE_HAS_GNOME_SCREENCAST
  std::shared_ptr<platf::gnome_screencast_t> findGnomeScreencast(const std::string &displayName) {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);
    for (const auto &[_, display] : virtual_displays) {
      if (display.name == displayName) {
        return display.screencast;
      }
    }
    return nullptr;
  }

  std::string gnomeVirtualConnector() {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);
    for (const auto &[_, display] : virtual_displays) {
      if (display.screencast) {
        return display.screencast->connector();
      }
    }
    return {};
  }

  bool fallBackToEvdi(const std::shared_ptr<platf::gnome_screencast_t> &screencast) {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);
    screencast->stop();
    bool attached = false;
    for (auto &[_, display] : virtual_displays) {
      if (display.screencast == screencast) {
        display.screencast.reset();
        attach_evdi_locked(display);
        attached = attached || display.using_evdi;
      }
    }
    return attached;
  }
#endif

  int getEvdiCardIndex(const std::string &displayName) {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);
    for (const auto &[guid, vdinfo] : virtual_displays) {
      if (vdinfo.name == displayName && vdinfo.using_evdi) {
        return vdinfo.device_index;
      }
    }
    return -1;
  }

  std::string firstCapturableVirtualDisplay() {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);
    for (const auto &[guid, vdinfo] : virtual_displays) {
      if (vdinfo.active && vdinfo.can_capture()) {
        return vdinfo.name;
      }
    }
    return {};
  }

  // ==========================================================================
  // EVDI frame consumer implementation
  // ==========================================================================

  namespace {
    std::string find_guid_by_name_locked(const std::string &displayName) {
      for (const auto &[guid, vdinfo] : virtual_displays) {
        if (vdinfo.name == displayName && vdinfo.using_evdi) {
          return guid;
        }
      }
      return {};
    }

    void on_update_ready(int /*buffer_id*/, void *user_data) {
      auto *state = static_cast<CaptureState *>(user_data);
      if (state) {
        state->update_ready.store(true, std::memory_order_release);
      }
    }

    void on_mode_changed(struct evdi_mode mode, void *user_data) {
      auto *state = static_cast<CaptureState *>(user_data);
      if (state) {
        if (state->mode_pixel_format.load(std::memory_order_acquire) != mode.pixel_format) {
          state->has_cached_frame = false;
        }
        state->mode_width.store(mode.width, std::memory_order_release);
        state->mode_height.store(mode.height, std::memory_order_release);
        state->mode_pixel_format.store(mode.pixel_format, std::memory_order_release);
        state->mode_ready.store(true, std::memory_order_release);
      }
    }

    void on_dpms(int /*dpms_mode*/, void * /*user_data*/) {
    }

    void on_crtc_state(int /*state*/, void * /*user_data*/) {
    }

    void on_cursor_set(struct evdi_cursor_set cursor_set, void *user_data) {
      auto *state = static_cast<CaptureState *>(user_data);
      if (!state) return;
      std::lock_guard<std::mutex> lock(state->cursor_mutex);
      state->cursor_dirty = true;
      if (!cursor_set.enabled || cursor_set.buffer == nullptr ||
          cursor_set.width == 0 || cursor_set.height == 0) {
        state->cursor_enabled.store(false, std::memory_order_release);
        return;
      }
      state->cursor_width = static_cast<int>(cursor_set.width);
      state->cursor_height = static_cast<int>(cursor_set.height);
      state->cursor_hot_x = cursor_set.hot_x;
      state->cursor_hot_y = cursor_set.hot_y;
      state->cursor_pixel_format = cursor_set.pixel_format ? cursor_set.pixel_format : kDrmFormatARGB8888;
      size_t bytes = static_cast<size_t>(cursor_set.width) * cursor_set.height * 4;
      state->cursor_pixels.assign(bytes, 0);
      std::memcpy(state->cursor_pixels.data(), cursor_set.buffer, bytes);
      state->cursor_enabled.store(true, std::memory_order_release);
    }

    void on_cursor_move(struct evdi_cursor_move cursor_move, void *user_data) {
      auto *state = static_cast<CaptureState *>(user_data);
      if (!state) return;
      state->cursor_dirty = true;
      state->cursor_pos_x.store(cursor_move.x, std::memory_order_release);
      state->cursor_pos_y.store(cursor_move.y, std::memory_order_release);
    }
  }  // namespace

  bool registerCaptureBuffer(const std::string &displayName) {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);

    auto guid = find_guid_by_name_locked(displayName);
    if (guid.empty()) {
      BOOST_LOG(warning) << "[VDISPLAY] registerCaptureBuffer: display "
                         << displayName << " not found or not EVDI";
      return false;
    }

    auto &vdinfo = virtual_displays[guid];
    if (!vdinfo.using_evdi || !vdinfo.handle) {
      BOOST_LOG(warning) << "[VDISPLAY] registerCaptureBuffer: no EVDI handle for "
                         << displayName;
      return false;
    }

    if (capture_states.count(guid)) {
      return true;
    }

    auto state = std::make_shared<CaptureState>();
    state->width = vdinfo.scanout_width > 0 ? vdinfo.scanout_width : static_cast<int>(vdinfo.width);
    state->height = vdinfo.scanout_height > 0 ? vdinfo.scanout_height : static_cast<int>(vdinfo.height);
    state->stride = state->width * 4;
    state->buffer.assign(static_cast<size_t>(state->stride) * state->height, 0);
    state->dirty_rects.assign(16, evdi_rect {0, 0, 0, 0});
    state->buffer_id = 1;
    state->update_ready.store(false, std::memory_order_release);
    state->mode_ready.store(true, std::memory_order_release);
    state->mode_width.store(state->width, std::memory_order_release);
    state->mode_height.store(state->height, std::memory_order_release);

    evdi_buffer ebuf {};
    ebuf.id = state->buffer_id;
    ebuf.buffer = state->buffer.data();
    ebuf.width = state->width;
    ebuf.height = state->height;
    ebuf.stride = state->stride;
    ebuf.rects = state->dirty_rects.data();
    ebuf.rect_count = static_cast<int>(state->dirty_rects.size());

    evdi.register_buffer(vdinfo.handle, ebuf);

    if (evdi.enable_cursor_events) {
      evdi.enable_cursor_events(vdinfo.handle, true);
    }

    BOOST_LOG(info) << "[VDISPLAY] Registered capture buffer for " << displayName
                    << " (" << state->width << "x" << state->height
                    << ", " << state->buffer.size() << " bytes)";

    capture_states.emplace(guid, std::move(state));
    return true;
  }

  void blendCursor(const std::string &displayName,
                   uint8_t *dst,
                   int dst_width,
                   int dst_height,
                   int dst_stride) {
    if (!dst || dst_width <= 0 || dst_height <= 0) return;

    std::shared_ptr<CaptureState> state;
    {
      std::lock_guard<std::mutex> lock(vdisplay_mutex);
      auto guid = find_guid_by_name_locked(displayName);
      if (guid.empty()) return;
      auto cs_it = capture_states.find(guid);
      if (cs_it == capture_states.end()) return;
      state = cs_it->second;
    }

    if (!state->cursor_enabled.load(std::memory_order_acquire)) return;

    std::lock_guard<std::mutex> cursor_lock(state->cursor_mutex);
    if (state->cursor_pixels.empty() ||
        state->cursor_width <= 0 ||
        state->cursor_height <= 0) {
      return;
    }

    int cursor_x = state->cursor_pos_x.load(std::memory_order_acquire) - state->cursor_hot_x;
    int cursor_y = state->cursor_pos_y.load(std::memory_order_acquire) - state->cursor_hot_y;

    const uint8_t *cursor = state->cursor_pixels.data();
    const int cw = state->cursor_width;
    const int ch = state->cursor_height;
    const bool swap_rb = is_xbgr_memory_order(state->cursor_pixel_format);

    for (int row = 0; row < ch; ++row) {
      int dy = cursor_y + row;
      if (dy < 0 || dy >= dst_height) continue;
      for (int col = 0; col < cw; ++col) {
        int dx = cursor_x + col;
        if (dx < 0 || dx >= dst_width) continue;

        const uint8_t *src_px = cursor + (row * cw + col) * 4;
        uint8_t *dst_px = dst + dy * dst_stride + dx * 4;
        uint8_t a = src_px[3];
        if (a == 0) continue;

        // Target dst is BGRX in memory ([0]=B, [1]=G, [2]=R).
        uint8_t sb = swap_rb ? src_px[2] : src_px[0];
        uint8_t sg = src_px[1];
        uint8_t sr = swap_rb ? src_px[0] : src_px[2];
        if (a == 255) {
          dst_px[0] = sb;
          dst_px[1] = sg;
          dst_px[2] = sr;
        } else {
          uint16_t inv_a = 255 - a;
          dst_px[0] = static_cast<uint8_t>(sb + (dst_px[0] * inv_a) / 255);
          dst_px[1] = static_cast<uint8_t>(sg + (dst_px[1] * inv_a) / 255);
          dst_px[2] = static_cast<uint8_t>(sr + (dst_px[2] * inv_a) / 255);
        }
      }
    }
  }

  void resetModeReady(const std::string &displayName) {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);
    auto guid = find_guid_by_name_locked(displayName);
    if (guid.empty()) return;
    auto cs_it = capture_states.find(guid);
    if (cs_it == capture_states.end()) return;
    auto &state = *cs_it->second;
    std::lock_guard<std::mutex> grab_lock(state.grab_mutex);
    state.has_cached_frame = false;
    state.mode_ready.store(false, std::memory_order_release);
    state.update_ready.store(false, std::memory_order_release);
  }

  void unregisterCaptureBuffer(const std::string &displayName) {
    std::lock_guard<std::mutex> lock(vdisplay_mutex);

    auto guid = find_guid_by_name_locked(displayName);
    if (guid.empty()) {
      return;
    }

    auto cs_it = capture_states.find(guid);
    if (cs_it == capture_states.end()) {
      return;
    }

    auto &vdinfo = virtual_displays[guid];
    auto state = cs_it->second;
    std::lock_guard<std::mutex> grab_lock(state->grab_mutex);
    state->registered = false;
    vdinfo.scanout_width = state->mode_width.load(std::memory_order_acquire);
    vdinfo.scanout_height = state->mode_height.load(std::memory_order_acquire);
    if (vdinfo.handle && evdi.unregister_buffer) {
      evdi.unregister_buffer(vdinfo.handle, state->buffer_id);
    }
    capture_states.erase(cs_it);

    BOOST_LOG(info) << "[VDISPLAY] Unregistered capture buffer for " << displayName;
  }

  int captureFrame(const std::string &displayName, CapturedFrame *frame, int timeout_ms) {
    if (!frame) {
      return -1;
    }

    evdi_handle handle = nullptr;
    std::shared_ptr<CaptureState> state;
    {
      std::lock_guard<std::mutex> lock(vdisplay_mutex);
      auto guid = find_guid_by_name_locked(displayName);
      if (guid.empty()) return -1;
      auto cs_it = capture_states.find(guid);
      if (cs_it == capture_states.end()) return -1;
      auto &vdinfo = virtual_displays[guid];
      if (!vdinfo.handle) return -1;
      handle = vdinfo.handle;
      state = cs_it->second;
    }

    std::lock_guard<std::mutex> grab_lock(state->grab_mutex);
    if (!state->registered) {
      return -1;
    }

    int fd = evdi.get_event_ready(handle);
    if (fd < 0) {
      return -1;
    }

    evdi_event_context ctx {};
    ctx.dpms_handler = on_dpms;
    ctx.mode_changed_handler = on_mode_changed;
    ctx.update_ready_handler = on_update_ready;
    ctx.crtc_state_handler = on_crtc_state;
    ctx.cursor_set_handler = on_cursor_set;
    ctx.cursor_move_handler = on_cursor_move;
    ctx.user_data = state.get();

    const auto resize_for_mode = [&]() {
      const int new_width = state->mode_width.load(std::memory_order_acquire);
      const int new_height = state->mode_height.load(std::memory_order_acquire);
      if (new_width <= 0 || new_height <= 0 ||
          (new_width == state->width && new_height == state->height)) {
        return false;
      }
      BOOST_LOG(info) << "[VDISPLAY] EVDI scanout changed to "
                      << new_width << "x" << new_height << "; resizing capture buffer";
      if (evdi.unregister_buffer) {
        evdi.unregister_buffer(handle, state->buffer_id);
      }
      state->width = new_width;
      state->height = new_height;
      state->stride = new_width * 4;
      state->buffer.assign(static_cast<size_t>(state->stride) * state->height, 0);
      state->has_cached_frame = false;

      evdi_buffer buffer {};
      buffer.id = state->buffer_id;
      buffer.buffer = state->buffer.data();
      buffer.width = state->width;
      buffer.height = state->height;
      buffer.stride = state->stride;
      buffer.rects = state->dirty_rects.data();
      buffer.rect_count = static_cast<int>(state->dirty_rects.size());
      evdi.register_buffer(handle, buffer);
      return true;
    };

    // Drain any queued mode/cursor events before checking update.
    struct pollfd events {fd, POLLIN, 0};
    if (poll(&events, 1, 0) > 0 && (events.revents & POLLIN)) {
      evdi.handle_events(handle, &ctx);
    }
    if (!state->mode_ready.load(std::memory_order_acquire)) {
      return 1;
    }
    resize_for_mode();

    bool ready = state->update_ready.exchange(false, std::memory_order_acq_rel);
    if (ready) {
      state->update_pending = false;
    } else if (!state->update_pending) {
      ready = evdi.request_update(handle, state->buffer_id);
      state->update_pending = !ready;
    }

    using clock = std::chrono::steady_clock;
    const auto deadline = clock::now() + std::chrono::milliseconds(timeout_ms);
    auto cursor_deadline = clock::time_point::max();
    while (!ready) {
      const auto now = clock::now();
      if (state->cursor_dirty && state->has_cached_frame) {
        if (cursor_deadline == clock::time_point::max()) {
          cursor_deadline = now + std::chrono::milliseconds(4);
        }
        if (now >= std::min(cursor_deadline, deadline)) {
          break;
        }
      }
      if (now >= deadline) {
        return 1;
      }

      const auto wake = std::min(cursor_deadline, deadline);
      const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(wake - now);
      pollfd pfd {fd, POLLIN, 0};
      const int rc = poll(&pfd, 1, static_cast<int>(remaining.count()));
      if (rc < 0 && errno != EINTR) {
        return -1;
      }
      if (rc > 0) {
        if (!(pfd.revents & POLLIN)) {
          return -1;
        }
        evdi.handle_events(handle, &ctx);
        if (resize_for_mode()) {
          cursor_deadline = clock::time_point::max();
        }
        ready = state->update_ready.exchange(false, std::memory_order_acq_rel);
        if (ready) {
          state->update_pending = false;
        }
      }
    }

    int num_rects = 0;
    if (ready) {
      num_rects = static_cast<int>(state->dirty_rects.size());
      evdi.grab_pixels(handle, state->dirty_rects.data(), &num_rects);
      state->has_cached_frame = true;
    }
    state->cursor_dirty = false;

    timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);

    frame->data = state->buffer.data();
    frame->width = state->width;
    frame->height = state->height;
    frame->stride = state->stride;
    frame->pixel_format = state->mode_pixel_format.load(std::memory_order_acquire);
    frame->timestamp_ns = static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ull +
                          static_cast<uint64_t>(ts.tv_nsec);
    frame->dirty_rect_count = num_rects;
    frame->buffer_owner = state;

    return 0;
  }

}  // namespace VDISPLAY
