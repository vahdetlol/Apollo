/**
 * @file src/platform/linux/gnome_screencast.cpp
 * @brief GDBus session and shared-memory PipeWire capture for Mutter.
 */
#include "gnome_screencast.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <optional>
#include <cstring>
#include <vector>

#include <gio/gio.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>

#include "src/logging.h"
#include "src/utility.h"
#include "virtual_display.h"

namespace platf {
  namespace {

    constexpr auto service = "org.gnome.Mutter.ScreenCast";
    constexpr auto session_interface = "org.gnome.Mutter.ScreenCast.Session";
    constexpr auto display_config = "org.gnome.Mutter.DisplayConfig";
    constexpr auto stream_interface = "org.gnome.Mutter.ScreenCast.Stream";
    constexpr uint32_t drm_xrgb8888 = 0x34325258u;  // BGRx in memory on little-endian Linux.

    using variant_ptr = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;

  }  // namespace

  struct gnome_screencast_t::impl_t {
    GDBusConnection *bus {};
    std::string session_path;
    std::string connector;
    std::atomic<bool> stopped {false};
    VDISPLAY::CapturedFrame initial_format {};
    pw_thread_loop *loop {};
    pw_stream *stream {};
    bool loop_started {};
    bool failed {};
    spa_video_info_raw format {};
    pw_buffer *latest {};


    ~impl_t() {
      if (loop_started) {
        pw_thread_loop_stop(loop);
      }
      if (stream) {
        pw_stream_destroy(stream);
      }
      if (loop) {
        pw_thread_loop_destroy(loop);
      }
      stop();
      if (bus) {
        g_dbus_connection_close_sync(bus, nullptr, nullptr);
        g_clear_object(&bus);
      }
    }

    bool open_bus() {
      // A dedicated connection lets Mutter reclaim the session if Stop fails.
      auto *address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
      if (!address) {
        return false;
      }
      const auto flags = static_cast<GDBusConnectionFlags>(
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION);
      bus = g_dbus_connection_new_for_address_sync(address, flags, nullptr, nullptr, nullptr);
      g_free(address);
      return bus != nullptr;
    }

    void stop() {
      if (!session_path.empty() && !stopped.exchange(true)) {
        call(session_path.c_str(), session_interface, "Stop", nullptr, G_VARIANT_TYPE_UNIT, false);
      }
    }

    variant_ptr call(const char *path, const char *interface, const char *method,
                     GVariant *args, const GVariantType *reply_type, bool log_error = true, const char *destination = service) {
      GError *error = nullptr;
      auto *result = g_dbus_connection_call_sync(
        bus, destination, path, interface, method, args, reply_type,
        G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, &error);
      if (error && log_error) {
        BOOST_LOG(warning) << "[gnome_screencast] " << method << ": " << error->message;
      }
      g_clear_error(&error);
      return {result, g_variant_unref};
    }

    std::optional<std::vector<std::string>> virtual_connectors() {
      auto state = call("/org/gnome/Mutter/DisplayConfig", display_config, "GetCurrentState",
                        nullptr, G_VARIANT_TYPE("(ua((ssss)a(siiddada{sv})a{sv})a(iiduba(ssss)a{sv})a{sv})"),
                        true, display_config);
      if (!state) {
        return std::nullopt;
      }
      variant_ptr monitors {g_variant_get_child_value(state.get(), 1), g_variant_unref};
      std::vector<std::string> names;
      for (gsize i = 0; i < g_variant_n_children(monitors.get()); ++i) {
        variant_ptr monitor {g_variant_get_child_value(monitors.get(), i), g_variant_unref};
        variant_ptr identity {g_variant_get_child_value(monitor.get(), 0), g_variant_unref};
        const char *name, *vendor, *product, *serial;
        g_variant_get(identity.get(), "(&s&s&s&s)", &name, &vendor, &product, &serial);
        if (std::strcmp(vendor, "MetaVendor") == 0 && std::strcmp(product, "Virtual remote monitor") == 0) {
          names.emplace_back(name);
        }
      }
      return names;
    }

    uint32_t start_session(const std::string &output, spa_rectangle size, uint32_t fps) {
      GVariantBuilder options;
      g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
      auto session = call("/org/gnome/Mutter/ScreenCast", service, "CreateSession",
                          g_variant_new("(a{sv})", &options), G_VARIANT_TYPE("(o)"));
      if (!session) {
        return PW_ID_ANY;
      }
      const char *path;
      g_variant_get(session.get(), "(&o)", &path);
      session_path = path;

      g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
      g_variant_builder_add(&options, "{sv}", "cursor-mode", g_variant_new_uint32(1));
      const char *method = "RecordMonitor";
      GVariant *arguments;
      if (output.empty()) {
        method = "RecordVirtual";
        GVariantBuilder modes;
        GVariantBuilder mode;
        g_variant_builder_init(&modes, G_VARIANT_TYPE("aa{sv}"));
        g_variant_builder_init(&mode, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&mode, "{sv}", "size", g_variant_new("(uu)", size.width, size.height));
        g_variant_builder_add(&mode, "{sv}", "refresh-rate", g_variant_new_double(fps));
        g_variant_builder_add(&mode, "{sv}", "is-preferred", g_variant_new_boolean(TRUE));
        g_variant_builder_add_value(&modes, g_variant_builder_end(&mode));
        g_variant_builder_add(&options, "{sv}", "modes", g_variant_builder_end(&modes));
        arguments = g_variant_new("(a{sv})", &options);
      } else {
        arguments = g_variant_new("(sa{sv})", output.c_str(), &options);
      }
      auto recording = call(session_path.c_str(), session_interface, method, arguments, G_VARIANT_TYPE("(o)"));
      if (!recording) {
        return PW_ID_ANY;
      }
      g_variant_get(recording.get(), "(&o)", &path);

      // Subscribe before Start, dispatching the node signal on a private context.
      uint32_t node = PW_ID_ANY;
      auto *context = g_main_context_new();
      g_main_context_push_thread_default(context);
      const auto subscription = g_dbus_connection_signal_subscribe(
        bus, service, stream_interface, "PipeWireStreamAdded", path, nullptr,
        G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *args, gpointer data) {
          g_variant_get(args, "(u)", static_cast<uint32_t *>(data));
        },
        &node, nullptr);

      if (call(session_path.c_str(), session_interface, "Start", nullptr, G_VARIANT_TYPE_UNIT)) {
        bool expired = false;
        auto *timer = g_timeout_source_new(2000);
        g_source_set_callback(timer, [](gpointer data) -> gboolean {
          *static_cast<bool *>(data) = true;
          return G_SOURCE_REMOVE;
        }, &expired, nullptr);
        g_source_attach(timer, context);
        while (node == PW_ID_ANY && !expired) {
          g_main_context_iteration(context, TRUE);
        }
        g_source_destroy(timer);
        g_source_unref(timer);
      }

      g_dbus_connection_signal_unsubscribe(bus, subscription);
      g_main_context_pop_thread_default(context);
      g_main_context_unref(context);
      return node;
    }

    static void on_state(void *data, pw_stream_state, pw_stream_state state, const char *error) {
      auto &self = *static_cast<impl_t *>(data);
      if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED) {
        if (error) {
          BOOST_LOG(warning) << "[gnome_screencast] PipeWire: " << error;
        }
        self.failed = true;
        pw_thread_loop_signal(self.loop, false);
      }
    }

    static void on_format(void *data, uint32_t id, const spa_pod *param) {
      auto &self = *static_cast<impl_t *>(data);
      if (id != SPA_PARAM_Format) {
        return;
      }
      if (self.latest) {
        pw_stream_queue_buffer(self.stream, self.latest);
        self.latest = nullptr;
      }
      self.format = {};
      if (!param || spa_format_video_raw_parse(param, &self.format) < 0) {
        return;
      }

      // Omitting a DRM modifier selects Mutter's shared-memory buffers.
      std::array<uint8_t, 256> storage;
      spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage.data(), storage.size());
      const spa_pod *buffers = static_cast<const spa_pod *>(spa_pod_builder_add_object(
        &builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1u << SPA_DATA_MemFd) | (1u << SPA_DATA_MemPtr))));
      pw_stream_update_params(self.stream, &buffers, 1);
    }

    static void on_process(void *data) {
      auto &self = *static_cast<impl_t *>(data);
      while (auto *buffer = pw_stream_dequeue_buffer(self.stream)) {
        const auto *spa_buffer = buffer->buffer;
        if (spa_buffer->n_datas != 1 || !spa_buffer->datas[0].data ||
            (spa_buffer->datas[0].type != SPA_DATA_MemFd && spa_buffer->datas[0].type != SPA_DATA_MemPtr) ||
            !spa_buffer->datas[0].chunk || spa_buffer->datas[0].chunk->size == 0) {
          pw_stream_queue_buffer(self.stream, buffer);
          continue;
        }
        if (self.latest) {
          pw_stream_queue_buffer(self.stream, self.latest);
        }
        self.latest = buffer;
      }
      pw_thread_loop_signal(self.loop, false);
    }

    static void on_remove_buffer(void *data, pw_buffer *buffer) {
      auto &self = *static_cast<impl_t *>(data);
      if (self.latest == buffer) {
        self.latest = nullptr;
      }
    }

    bool connect(uint32_t node, spa_rectangle size, uint32_t fps) {
      static const bool initialized = [] {
        pw_init(nullptr, nullptr);
        return true;
      }();
      (void) initialized;

      loop = pw_thread_loop_new("apollo-screencast", nullptr);
      if (!loop) {
        return false;
      }
      stream = pw_stream_new_simple(
        pw_thread_loop_get_loop(loop), "Apollo ScreenCast",
        pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", nullptr),
        &events, this);
      if (!stream) {
        return false;
      }

      std::array<uint8_t, 512> storage;
      spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage.data(), storage.size());
      spa_rectangle min_size = SPA_RECTANGLE(1, 1);
      spa_rectangle max_size = SPA_RECTANGLE(16384, 16384);
      spa_rectangle default_size = SPA_RECTANGLE(1920, 1080);
      spa_pod_frame format_frame;
      spa_pod_builder_push_object(&builder, &format_frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
      spa_pod_builder_add(&builder,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(3, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA),
        0);
      if (size.width) {
        const spa_fraction rate = SPA_FRACTION(fps, 1);
        spa_pod_builder_add(&builder,
          SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size),
          SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_Fraction(&rate),
          0);
      } else {
        spa_pod_builder_add(&builder,
          SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&default_size, &min_size, &max_size),
          0);
      }
      const auto *params = static_cast<const spa_pod *>(spa_pod_builder_pop(&builder, &format_frame));

      auto flags = static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                                                 PW_STREAM_FLAG_DONT_RECONNECT);
      if (pw_stream_connect(stream, PW_DIRECTION_INPUT, node, flags, &params, 1) < 0 ||
          pw_thread_loop_start(loop) < 0) {
        return false;
      }
      loop_started = true;
      return true;
    }

    int capture(VDISPLAY::CapturedFrame &frame, std::vector<uint8_t> *pixels, int timeout_ms) {
      pw_thread_loop_lock(loop);
      struct unlock_t {
        pw_thread_loop *loop;
        ~unlock_t() { pw_thread_loop_unlock(loop); }
      } unlock {loop};

      timespec deadline {};
      pw_thread_loop_get_time(loop, &deadline, static_cast<int64_t>(timeout_ms) * SPA_NSEC_PER_MSEC);
      while (!latest && !failed) {
        if (pw_thread_loop_timed_wait_full(loop, &deadline) < 0) {
          return 1;
        }
      }
      if (failed) {
        return -1;
      }

      const auto &data = latest->buffer->datas[0];
      const auto &chunk = *data.chunk;
      const auto width = format.size.width;
      const auto height = format.size.height;
      const auto row_bytes = width * 4;
      const auto offset = chunk.offset;
      if (width == 0 || height == 0 || width > 16384 || height > 16384 ||
          chunk.stride < static_cast<int32_t>(row_bytes) || offset > data.maxsize ||
          static_cast<uint64_t>(height - 1) * chunk.stride + row_bytes > std::min(data.maxsize - offset, chunk.size)) {
        pw_stream_queue_buffer(stream, latest);
        latest = nullptr;
        return 1;
      }
      frame = {nullptr, static_cast<int>(width), static_cast<int>(height),
               static_cast<int>(row_bytes), drm_xrgb8888, 0, 1, {}};
      if (!pixels) {
        BOOST_LOG(info) << "[gnome_screencast] PipeWire " << width << "x" << height
                        << (data.type == SPA_DATA_MemFd ? " MemFd" : " MemPtr") << " with embedded cursor";
        return 0;
      }

      pixels->resize(static_cast<size_t>(row_bytes) * height);
      auto *src = static_cast<const uint8_t *>(data.data) + offset;
      if (chunk.stride == static_cast<int32_t>(row_bytes)) {
        std::memcpy(pixels->data(), src, pixels->size());
      } else {
        for (uint32_t y = 0; y < height; ++y) {
          std::memcpy(pixels->data() + static_cast<size_t>(y) * row_bytes,
                      src + static_cast<size_t>(y) * chunk.stride, row_bytes);
        }
      }

      pw_stream_queue_buffer(stream, latest);
      latest = nullptr;
      frame.data = pixels->data();
      return 0;
    }

    static const pw_stream_events events;
  };

  const pw_stream_events gnome_screencast_t::impl_t::events = [] {
    pw_stream_events events {};
    events.version = PW_VERSION_STREAM_EVENTS;
    events.state_changed = on_state;
    events.param_changed = on_format;
    events.remove_buffer = on_remove_buffer;
    events.process = on_process;
    return events;
  }();

  gnome_screencast_t::gnome_screencast_t(std::unique_ptr<impl_t> impl):
      impl_(std::move(impl)) {
  }

  gnome_screencast_t::~gnome_screencast_t() = default;

  std::unique_ptr<gnome_screencast_t> gnome_screencast_t::start(const std::string &connector) {
    auto impl = std::make_unique<impl_t>();
    if (connector.empty() || !impl->open_bus()) {
      return nullptr;
    }
    const auto node = impl->start_session(connector, {}, 0);
    if (node == PW_ID_ANY || !impl->connect(node, {}, 0) || impl->capture(impl->initial_format, nullptr, 2500) != 0) {
      return nullptr;
    }
    impl->connector = connector;
    BOOST_LOG(info) << "[gnome_screencast] Capturing Mutter connector " << connector;
    return std::unique_ptr<gnome_screencast_t>(new gnome_screencast_t(std::move(impl)));
  }

  std::unique_ptr<gnome_screencast_t> gnome_screencast_t::start_virtual(uint32_t width, uint32_t height, uint32_t fps) {
    auto impl = std::make_unique<impl_t>();
    if (!width || !height || width > 16384 || height > 16384 || !impl->open_bus()) {
      return nullptr;
    }

    const auto before = impl->virtual_connectors();
    if (!before) {
      return nullptr;
    }
    const auto size = SPA_RECTANGLE(width, height);
    const auto node = impl->start_session({}, size, fps);
    if (node == PW_ID_ANY || !impl->connect(node, size, fps) || impl->capture(impl->initial_format, nullptr, 2500) != 0) {
      return nullptr;
    }

    const auto after = impl->virtual_connectors();
    if (!after) {
      return nullptr;
    }
    for (const auto &name : *after) {
      if (std::find(before->begin(), before->end(), name) == before->end()) {
        if (!impl->connector.empty()) {
          return nullptr;
        }
        impl->connector = name;
      }
    }
    if (impl->connector.empty()) {
      return nullptr;
    }
    BOOST_LOG(info) << "[gnome_screencast] Created Mutter virtual connector " << impl->connector;
    return std::unique_ptr<gnome_screencast_t>(new gnome_screencast_t(std::move(impl)));
  }

  const std::string &gnome_screencast_t::connector() const {
    return impl_->connector;
  }

  void gnome_screencast_t::stop() {
    impl_->stop();
  }

  void gnome_screencast_t::initial_format(VDISPLAY::CapturedFrame &frame) const {
    frame = impl_->initial_format;
  }

  int gnome_screencast_t::capture(VDISPLAY::CapturedFrame &frame, std::vector<uint8_t> &pixels, int timeout_ms) {
    return impl_->capture(frame, &pixels, timeout_ms);
  }

}  // namespace platf
