/**
 * @file src/platform/linux/gnome_screencast.h
 * @brief Capture a Mutter output through its PipeWire ScreenCast stream.
 */
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace VDISPLAY {
  struct CapturedFrame;
}

namespace platf {

  class gnome_screencast_t {
  public:
    static std::unique_ptr<gnome_screencast_t> start(const std::string &connector);
    static std::unique_ptr<gnome_screencast_t> start_virtual(uint32_t width, uint32_t height, uint32_t fps);
    ~gnome_screencast_t();

    const std::string &connector() const;
    void stop();
    void initial_format(VDISPLAY::CapturedFrame &frame) const;

    // Frame data points into the caller's pixel buffer.
    int capture(VDISPLAY::CapturedFrame &frame, std::vector<uint8_t> &pixels, int timeout_ms = 200);

  private:
    struct impl_t;
    explicit gnome_screencast_t(std::unique_ptr<impl_t> impl);

    std::unique_ptr<impl_t> impl_;
  };

}  // namespace platf
