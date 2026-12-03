/**
 * @file src/platform/linux/gnome_blackout.cpp
 * @brief Paint black fullscreen surfaces on selected Wayland outputs.
 */
#include "display_backend.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <string_view>
#include <vector>

#include <gtk/gtk.h>

namespace platf {
  namespace {

    struct BlackoutWindow {
      int x {};
      int y {};
      GtkWidget *widget {};
      bool painted {};
    };

    bool parse_coordinate(std::string_view value, int &coordinate) {
      const auto end = value.data() + value.size();
      const auto result = std::from_chars(value.data(), end, coordinate);
      return result.ec == std::errc {} && result.ptr == end;
    }

    void after_paint(GdkFrameClock *, gpointer data) {
      auto &target = *static_cast<BlackoutWindow *>(data);
      auto *window = gtk_widget_get_window(target.widget);
      if (!window || !(gdk_window_get_state(window) & GDK_WINDOW_STATE_FULLSCREEN)) {
        return;
      }
      auto *display = gdk_window_get_display(window);
      auto *monitor = gdk_display_get_monitor_at_window(display, window);
      if (monitor) {
        GdkRectangle geometry {};
        gdk_monitor_get_geometry(monitor, &geometry);
        target.painted = geometry.x == target.x && geometry.y == target.y;
      }
    }

  }  // namespace

  int run_gnome_blackout(int argc, char *argv[]) {
    if (argc < 2 || argc % 2 != 0) {
      return 1;
    }

    std::vector<BlackoutWindow> targets(argc / 2);
    for (int i = 0; i < argc; i += 2) {
      if (!parse_coordinate(argv[i], targets[i / 2].x) ||
          !parse_coordinate(argv[i + 1], targets[i / 2].y)) {
        return 1;
      }
    }

    gdk_set_allowed_backends("wayland");
    if (!gtk_init_check(nullptr, nullptr)) {
      return 1;
    }

    auto *display = gdk_display_get_default();
    auto *screen = gdk_screen_get_default();
    auto *css = gtk_css_provider_new();
    gtk_css_provider_load_from_data(css, "window { background: #000; }", -1, nullptr);

    for (int i = 0; i < gdk_display_get_n_monitors(display); ++i) {
      GdkRectangle geometry {};
      gdk_monitor_get_geometry(gdk_display_get_monitor(display, i), &geometry);
      auto target = std::find_if(targets.begin(), targets.end(), [&](const auto &entry) {
        return entry.x == geometry.x && entry.y == geometry.y;
      });
      if (target == targets.end() || target->widget) {
        continue;
      }

      target->widget = gtk_window_new(GTK_WINDOW_TOPLEVEL);
      auto *window = GTK_WINDOW(target->widget);
      gtk_window_set_decorated(window, FALSE);
      gtk_window_set_accept_focus(window, FALSE);
      gtk_window_set_focus_on_map(window, FALSE);
      gtk_window_set_skip_taskbar_hint(window, TRUE);
      gtk_window_set_skip_pager_hint(window, TRUE);
      gtk_style_context_add_provider(gtk_widget_get_style_context(target->widget),
                                     GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
      gtk_window_fullscreen_on_monitor(window, screen, i);
      gtk_widget_realize(target->widget);
      g_signal_connect(gtk_widget_get_frame_clock(target->widget), "after-paint", G_CALLBACK(after_paint), &*target);
      gtk_widget_show(target->widget);
    }
    g_object_unref(css);

    // Give the physical output time to present the painted buffer before
    // asking the parent to apply the virtual-only layout.
    g_timeout_add(50, [](gpointer data) -> gboolean {
      const auto &windows = *static_cast<std::vector<BlackoutWindow> *>(data);
      if (!std::all_of(windows.begin(), windows.end(), [](const auto &window) { return window.painted; })) {
        return G_SOURCE_CONTINUE;
      }
      g_timeout_add(500, [](gpointer) -> gboolean {
        std::fputs("1", stdout);
        std::fflush(stdout);
        return G_SOURCE_REMOVE;
      }, nullptr);
      return G_SOURCE_REMOVE;
    }, &targets);

    // Bound the lifetime even if the parent dies during the layout change.
    g_timeout_add_seconds(15, [](gpointer) -> gboolean {
      gtk_main_quit();
      return G_SOURCE_REMOVE;
    }, nullptr);
    gtk_main();
    return 0;
  }

}  // namespace platf
