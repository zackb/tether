#include "camera_v4l2.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <linux/videodev2.h>
#include <string>
#include <sys/ioctl.h>
#include <tether/log.hpp>
#include <unistd.h>

namespace tether {

    namespace {

        std::string_view cap_field(const __u8* s, size_t n) {
            const auto* c = reinterpret_cast<const char*>(s);
            return {c, strnlen(c, n)};
        }

    } // namespace

    int open_camera_loopback(int width, int height) {
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator("/sys/class/video4linux", ec)) {
            // match on the sysfs name first to prevent opening real cameras
            std::string name;
            std::getline(std::ifstream(entry.path() / "name"), name);
            if (name != CAMERA_V4L2_CARD)
                continue;

            const std::string path = "/dev/" + entry.path().filename().string();
            const int fd = open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) {
                debug::log(WARN, "camera: could not open {}: {}", path, std::strerror(errno));
                continue;
            }
            v4l2_capability cap{};
            if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0 &&
                is_tether_loopback(cap_field(cap.driver, sizeof(cap.driver)), cap_field(cap.card, sizeof(cap.card)))) {
                v4l2_format fmt{};
                fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
                fmt.fmt.pix.width = uint32_t(width);
                fmt.fmt.pix.height = uint32_t(height);
                fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
                fmt.fmt.pix.field = V4L2_FIELD_NONE;
                fmt.fmt.pix.bytesperline = uint32_t(width);
                fmt.fmt.pix.sizeimage = uint32_t(width * height * 3 / 2);
                fmt.fmt.pix.colorspace = V4L2_COLORSPACE_SRGB;
                if (ioctl(fd, VIDIOC_S_FMT, &fmt) == 0) {
                    debug::log(INFO, "camera: also publishing on {}", path);
                    return fd;
                }
                debug::log(WARN, "camera: could not set the format on {}: {}", path, std::strerror(errno));
            }
            close(fd);
        }
        return -1;
    }

} // namespace tether
