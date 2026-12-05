#pragma once

#include <string_view>

namespace tether {

    // card_label of the v4l2loopback device for tetherd to write to it.
    inline constexpr std::string_view CAMERA_V4L2_CARD = "Tether Camera";

    // Whether a V4L2 device is the Tether loopback from its VIDIOC_QUERYCAP driver and card.
    inline bool is_tether_loopback(std::string_view driver, std::string_view card) {
        return driver == "v4l2 loopback" && card == CAMERA_V4L2_CARD;
    }

    // Opens the Tether v4l2loopback device as an I420 output of this size and returns
    // the fd to write frames to, or -1 when there is no such device.
    int open_camera_loopback(int width, int height);

} // namespace tether
