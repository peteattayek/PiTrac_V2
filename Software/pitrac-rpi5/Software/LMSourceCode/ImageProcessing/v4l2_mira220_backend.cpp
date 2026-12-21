/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v4l2_mira220_backend.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <regex>
#include <sstream>

#ifdef __linux__
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_map>
#endif

namespace golf_sim::v4 {

namespace {

uint32_t ExpectedMinBytesPerLine(CapturePixelFormat fmt, uint32_t width) {
    if (fmt == CapturePixelFormat::kRaw12P) {
        // Packed 12-bit: 3 bytes per 2 pixels = 2400 bytes for width 1600
        return (width * 3u) / 2u;
    }
    return width;  // GREY 8-bit = 1600 bytes
}

#ifdef __linux__
class ScopedFd {
public:
    explicit ScopedFd(int fd = -1) : fd_(fd) {}
    ~ScopedFd() { Reset(); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    int Get() const { return fd_; }
    int Release() {
        int out = fd_;
        fd_ = -1;
        return out;
    }
    void Reset(int new_fd = -1) {
        if (fd_ >= 0) ::close(fd_);
        fd_ = new_fd;
    }
private:
    int fd_ = -1;
};

class PosixCameraLockOps final : public ICameraLockOps {
public:
    ~PosixCameraLockOps() override { Release(); }

    bool AcquireExclusive(const std::string& lock_path, std::string& err) override {
        fd_ = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0660);
        if (fd_ < 0) {
            err = "Cannot open machine camera lock " + lock_path + ": " + std::strerror(errno);
            return false;
        }
        if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
            err = "Camera lock " + lock_path + " is held by another pitrac-cam owner";
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        return true;
    }

    void Release() override {
        if (fd_ >= 0) {
            ::flock(fd_, LOCK_UN);
            ::close(fd_);
            fd_ = -1;
        }
    }

private:
    int fd_ = -1;
};

class LinuxI2COps final : public II2CDeviceOps {
public:
    // Mira220 external trigger slave-mode register sequence (16-bit big-endian reg addr, 8-bit val).
    // Verified on PiTrac V2 7c.1 & 7c.2 (Software/camera-comparison/scripts/mira220-trigger.sh):
    //   0x1003 IMAGER_STATE: 0x04 stop at frame boundary, 0x08 slave, 0x10 master
    //   0x10F0 IMAGER_RUN:   0x00 stop, 0x01 start
    //   0x1001 bit 6 EXT_EVENT_SEL, bit 0 EXT_EXP_PW_SEL: clear both -> expose while REQ EXP high
    bool WriteMira220SlaveSequence(int i2c_bus, uint8_t addr, std::string& err) override {
        const std::string dev = "/dev/i2c-" + std::to_string(i2c_bus);
        ScopedFd fd(::open(dev.c_str(), O_RDWR | O_CLOEXEC));
        if (fd.Get() < 0) {
            err = "Cannot open " + dev + ": " + std::strerror(errno);
            return false;
        }
        if (::ioctl(fd.Get(), I2C_SLAVE_FORCE, addr) < 0) {
            err = "I2C_SLAVE_FORCE failed on " + dev + ": " + std::strerror(errno);
            return false;
        }

        auto read_reg = [&](uint16_t reg, uint8_t& val_out) -> bool {
            uint8_t reg_buf[2] = {static_cast<uint8_t>(reg >> 8), static_cast<uint8_t>(reg & 0xFF)};
            uint8_t rx = 0xFF;
            struct i2c_msg msgs[2]{};
            msgs[0].addr = addr;
            msgs[0].flags = 0;
            msgs[0].len = 2;
            msgs[0].buf = reg_buf;
            msgs[1].addr = addr;
            msgs[1].flags = I2C_M_RD;
            msgs[1].len = 1;
            msgs[1].buf = &rx;
            struct i2c_rdwr_ioctl_data data{msgs, 2};
            // I2C_RDWR returns the exact number of messages executed (must be 2).
            if (::ioctl(fd.Get(), I2C_RDWR, &data) != 2) return false;
            val_out = rx;
            return true;
        };
        auto write_reg = [&](uint16_t reg, uint8_t val) -> bool {
            uint8_t buf[3] = {static_cast<uint8_t>(reg >> 8), static_cast<uint8_t>(reg & 0xFF), val};
            struct i2c_msg msg{};
            msg.addr = addr;
            msg.flags = 0;
            msg.len = 3;
            msg.buf = buf;
            struct i2c_rdwr_ioctl_data data{&msg, 1};
            // I2C_RDWR returns the exact number of messages executed (must be 1).
            return ::ioctl(fd.Get(), I2C_RDWR, &data) == 1;
        };

        uint8_t before = 0;
        if (!read_reg(0x1001, before)) {
            err = "I2C read 0x1001 failed on " + dev + ": " + std::strerror(errno);
            return false;
        }
        const uint8_t target = static_cast<uint8_t>(before & ~0x41u);

        // Use IMAGER_STATE = 0x04 (STOP_AT_FRAME, mira220.c MIRA220_IMAGER_STATE_STOP_AT_FRAME)
        // so MIPI CSI-2 stops cleanly on a frame boundary instead of mid-row, preventing partial
        // Y12P/Y8 DMA frames in RP1-CFE before entering slave mode (0x08).
        bool ok = write_reg(0x1003, 0x04) && write_reg(0x10F0, 0x00);
        if (ok) {
            ::usleep(45000);  // 45 ms frame-boundary stop settle
            ok = write_reg(0x1001, target) &&
                 write_reg(0x1003, 0x08) &&
                 write_reg(0x10F0, 0x01);
        }
        if (!ok) {
            err = "Mira220 slave switch I2C sequence failed on " + dev + ": " + std::strerror(errno);
        }
        return ok;
    }

    bool ReadReg16(int i2c_bus, uint8_t addr, uint16_t reg, uint8_t& val_out, std::string& err) override {
        const std::string dev = "/dev/i2c-" + std::to_string(i2c_bus);
        ScopedFd fd(::open(dev.c_str(), O_RDWR | O_CLOEXEC));
        if (fd.Get() < 0) {
            err = "Cannot open " + dev + ": " + std::strerror(errno);
            return false;
        }
        if (::ioctl(fd.Get(), I2C_SLAVE_FORCE, addr) < 0) {
            err = "I2C_SLAVE_FORCE failed on " + dev + ": " + std::strerror(errno);
            return false;
        }
        uint8_t reg_buf[2] = {static_cast<uint8_t>(reg >> 8), static_cast<uint8_t>(reg & 0xFF)};
        uint8_t rx = 0xFF;
        struct i2c_msg msgs[2]{};
        msgs[0].addr = addr;
        msgs[0].flags = 0;
        msgs[0].len = 2;
        msgs[0].buf = reg_buf;
        msgs[1].addr = addr;
        msgs[1].flags = I2C_M_RD;
        msgs[1].len = 1;
        msgs[1].buf = &rx;
        struct i2c_rdwr_ioctl_data data{msgs, 2};
        // I2C_RDWR must return exact executed message count (2).
        const bool ok = (::ioctl(fd.Get(), I2C_RDWR, &data) == 2);
        if (!ok) {
            err = "I2C read failed on " + dev + ": " + std::strerror(errno);
        } else {
            val_out = rx;
        }
        return ok;
    }
};

struct MediaMiraInfo {
    std::string media_dev;
    std::string entity_name;
    int i2c_bus = -1;
    std::string subdev;
    std::string video_dev;
};

static std::string RunCaptureStdout(const std::string& cmd) {
    std::string out;
    FILE* fp = ::popen(cmd.c_str(), "r");
    if (!fp) return out;
    char buf[512];
    while (std::fgets(buf, sizeof(buf), fp) != nullptr) {
        out += buf;
    }
    ::pclose(fp);
    return out;
}

static bool ProbeMediaMira220(const std::string& media_dev, MediaMiraInfo& info_out) {
    const std::string topo = RunCaptureStdout("media-ctl -d " + media_dev + " -p 2>/dev/null");
    if (topo.empty()) return false;

    std::smatch m_ent;
    std::regex re_ent(R"(entity\s+\d+:\s+(mira220\s+(\d+)-0054)\s+\()");
    if (!std::regex_search(topo, m_ent, re_ent)) return false;

    info_out.media_dev = media_dev;
    info_out.entity_name = m_ent[1].str();
    info_out.i2c_bus = std::stoi(m_ent[2].str());

    // Resolve sensor subdev and capture video node via media-ctl -e
    auto trim = [](std::string s) {
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
        return s;
    };
    info_out.subdev = trim(RunCaptureStdout("media-ctl -d " + media_dev + " -e '" + info_out.entity_name + "' 2>/dev/null"));
    info_out.video_dev = trim(RunCaptureStdout("media-ctl -d " + media_dev + " -e rp1-cfe-csi2_ch0 2>/dev/null"));
    return !info_out.subdev.empty() && !info_out.video_dev.empty();
}

class LinuxV4L2Ops final : public IV4L2DeviceOps {
public:
    struct MmapSlot {
        void* ptr = nullptr;
        size_t len = 0;
    };
    struct StreamState {
        int fd = -1;
        uint32_t width = kMira220Width;
        uint32_t height = kMira220Height;
        uint32_t roi_y = 0;
        uint32_t bytes_per_line = kMira220Width;
        CapturePixelFormat fmt = CapturePixelFormat::kGrey8;
        std::vector<MmapSlot> buffers;

        StreamState() = default;
        StreamState(const StreamState&) = delete;
        StreamState& operator=(const StreamState&) = delete;
        StreamState(StreamState&& other) noexcept
            : fd(other.fd),
              width(other.width),
              height(other.height),
              roi_y(other.roi_y),
              bytes_per_line(other.bytes_per_line),
              fmt(other.fmt),
              buffers(std::move(other.buffers)) {
            other.fd = -1;
            other.buffers.clear();
        }
        StreamState& operator=(StreamState&& other) noexcept {
            if (this != &other) {
                Release();
                fd = other.fd;
                width = other.width;
                height = other.height;
                roi_y = other.roi_y;
                bytes_per_line = other.bytes_per_line;
                fmt = other.fmt;
                buffers = std::move(other.buffers);
                other.fd = -1;
                other.buffers.clear();
            }
            return *this;
        }
        ~StreamState() { Release(); }

        void Release() {
            if (fd >= 0) {
                enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
                (void)::ioctl(fd, VIDIOC_STREAMOFF, &type);
            }
            for (auto& slot : buffers) {
                if (slot.ptr != nullptr && slot.ptr != MAP_FAILED && slot.len > 0) {
                    ::munmap(slot.ptr, slot.len);
                }
                slot.ptr = nullptr;
                slot.len = 0;
            }
            buffers.clear();
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
        }
    };

    ~LinuxV4L2Ops() override {
        // Safe key snapshot before erasing from streams_ (never erase while iterating).
        std::vector<std::string> devs;
        devs.reserve(streams_.size());
        for (const auto& kv : streams_) {
            devs.push_back(kv.first);
        }
        for (const auto& dev : devs) {
            CloseStream(dev);
        }
    }

    int SetSensorCropSelection(const std::string& media_dev, SubdevCropRect& rect_inout) override {
        const bool is_default_full =
            (rect_inout.left == static_cast<int32_t>(kMira220PixelArrayLeft) &&
             rect_inout.top == static_cast<int32_t>(kMira220PixelArrayTop) &&
             rect_inout.width == kMira220Width &&
             rect_inout.height == kMira220Height);
        if (media_dev.empty()) {
            return is_default_full ? 0 : EINVAL;
        }
        auto cache_it = media_info_cache_.find(media_dev);
        if (cache_it == media_info_cache_.end()) {
            MediaMiraInfo probed{};
            if (!ProbeMediaMira220(media_dev, probed)) {
                return ENODEV;
            }
            cache_it = media_info_cache_.emplace(media_dev, std::move(probed)).first;
        }
        const MediaMiraInfo& info = cache_it->second;
        video_to_subdev_[info.video_dev] = info.subdev;

        ScopedFd sub_fd(::open(info.subdev.c_str(), O_RDWR | O_CLOEXEC));
        if (sub_fd.Get() < 0) {
            return errno ? errno : EIO;
        }
        struct v4l2_subdev_selection sel{};
        sel.which = V4L2_SUBDEV_FORMAT_ACTIVE;
        sel.pad = 0;
        sel.target = V4L2_SEL_TGT_CROP;
        sel.r.left = rect_inout.left;
        sel.r.top = rect_inout.top;
        sel.r.width = rect_inout.width;
        sel.r.height = rect_inout.height;
        if (::ioctl(sub_fd.Get(), VIDIOC_SUBDEV_S_SELECTION, &sel) < 0) {
            return errno ? errno : EIO;
        }
        rect_inout.left = sel.r.left;
        rect_inout.top = sel.r.top;
        rect_inout.width = sel.r.width;
        rect_inout.height = sel.r.height;
        return 0;
    }

    bool ConfigureMediaGraph(const std::string& media_dev, CapturePixelFormat fmt,
                             uint32_t width, uint32_t height, uint32_t roi_y,
                             std::string& err) override {
        // Bench-validated RP1-CFE Mira220 media graph (Software/camera-comparison/scripts/configure-cameras.sh).
        // Cache static per-media-device entity topology and collapse reset + links + 3 pad formats
        // into one media-ctl invocation to minimize preview <-> slave transition dead time.
        if (width != kMira220Width || !ValidateMira220VerticalRoi(roi_y, height, &err)) {
            if (err.empty()) err = "Invalid Mira220 width/ROI geometry";
            return false;
        }
        if (media_dev.empty()) return true;
        auto cache_it = media_info_cache_.find(media_dev);
        if (cache_it == media_info_cache_.end()) {
            MediaMiraInfo probed{};
            if (!ProbeMediaMira220(media_dev, probed)) {
                err = "No mira220 entity found on " + media_dev;
                return false;
            }
            cache_it = media_info_cache_.emplace(media_dev, std::move(probed)).first;
        }
        const MediaMiraInfo& info = cache_it->second;
        video_to_subdev_[info.video_dev] = info.subdev;
        video_to_roi_y_[info.video_dev] = roi_y;

        const std::string mbus = (fmt == CapturePixelFormat::kRaw12P) ? "Y12_1X12" : "Y8_1X8";
        const std::string fmt_spec =
            "fmt:" + mbus + "/" + std::to_string(width) + "x" + std::to_string(height) + " field:none";
        const std::string cmd =
            "media-ctl -d " + media_dev +
            " -r"
            " -l '\"" + info.entity_name + "\":0 -> \"csi2\":0 [1], \"csi2\":4 -> \"rp1-cfe-csi2_ch0\":0 [1]'"
            " -V '\"" + info.entity_name + "\":0 [" + fmt_spec + "], "
                 "\"csi2\":0 [" + fmt_spec + "], "
                 "\"csi2\":4 [" + fmt_spec + "]' >/dev/null 2>&1";
        if (std::system(cmd.c_str()) != 0) {
            // Re-probe once on failure in case /dev/mediaN topology changed, then fail closed.
            media_info_cache_.erase(cache_it);
            err = "media-ctl step failed on " + media_dev + ": " + cmd;
            return false;
        }
        // When vertical ROI is active, confirm the subdev crop survived format propagation intact.
        if (roi_y != 0u || height != kMira220Height) {
            ScopedFd sub_fd(::open(info.subdev.c_str(), O_RDWR | O_CLOEXEC));
            if (sub_fd.Get() < 0) {
                err = "Failed opening sensor subdev " + info.subdev + " for crop readback: " + std::strerror(errno);
                return false;
            }
            struct v4l2_subdev_selection gsel{};
            gsel.which = V4L2_SUBDEV_FORMAT_ACTIVE;
            gsel.pad = 0;
            gsel.target = V4L2_SEL_TGT_CROP;
            if (::ioctl(sub_fd.Get(), VIDIOC_SUBDEV_G_SELECTION, &gsel) < 0) {
                err = "VIDIOC_SUBDEV_G_SELECTION failed on " + info.subdev + ": " + std::strerror(errno);
                return false;
            }
            if (gsel.r.left != static_cast<int32_t>(kMira220PixelArrayLeft) ||
                gsel.r.top != static_cast<int32_t>(kMira220PixelArrayTop + roi_y) ||
                gsel.r.width != width ||
                gsel.r.height != height) {
                err = "Sensor subdev crop drifted after media-ctl format propagation on " + info.subdev +
                      " (got top=" + std::to_string(gsel.r.top) + " h=" + std::to_string(gsel.r.height) +
                      ", expected top=" + std::to_string(kMira220PixelArrayTop + roi_y) +
                      " h=" + std::to_string(height) + ")";
                return false;
            }
        }
        return true;
    }

    bool OpenStream(const std::string& video_dev, CapturePixelFormat fmt,
                    uint32_t width, uint32_t height, uint32_t& bytes_per_line_out, std::string& err) override {
        CloseStream(video_dev);
        StreamState st{};
        st.fd = ::open(video_dev.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (st.fd < 0) {
            err = "Failed to open V4L2 device " + video_dev + ": " + std::strerror(errno);
            return false;
        }

        const uint32_t want_fourcc = (fmt == CapturePixelFormat::kRaw12P) ? V4L2_PIX_FMT_Y12P : V4L2_PIX_FMT_GREY;
        struct v4l2_format vfmt{};
        vfmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        vfmt.fmt.pix.width = width;
        vfmt.fmt.pix.height = height;
        vfmt.fmt.pix.pixelformat = want_fourcc;
        vfmt.fmt.pix.field = V4L2_FIELD_NONE;
        if (::ioctl(st.fd, VIDIOC_S_FMT, &vfmt) < 0) {
            err = "VIDIOC_S_FMT failed on " + video_dev + ": " + std::strerror(errno);
            return false;
        }
        // Strictly verify driver honored requested FourCC, geometry, and minimum stride!
        if (vfmt.fmt.pix.pixelformat != want_fourcc ||
            vfmt.fmt.pix.width != width ||
            vfmt.fmt.pix.height != height ||
            vfmt.fmt.pix.bytesperline < ExpectedMinBytesPerLine(fmt, width)) {
            err = "VIDIOC_S_FMT returned mismatched pixelformat/geometry/stride on " + video_dev;
            return false;
        }

        struct v4l2_requestbuffers req{};
        req.count = 16;
        req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        req.memory = V4L2_MEMORY_MMAP;
        if (::ioctl(st.fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 4) {
            err = "VIDIOC_REQBUFS failed on " + video_dev;
            return false;
        }

        st.width = vfmt.fmt.pix.width;
        st.height = vfmt.fmt.pix.height;
        auto roi_it = video_to_roi_y_.find(video_dev);
        st.roi_y = (roi_it != video_to_roi_y_.end()) ? roi_it->second : 0u;
        st.bytes_per_line = vfmt.fmt.pix.bytesperline;
        st.fmt = fmt;
        st.buffers.resize(req.count);

        for (uint32_t i = 0; i < req.count; ++i) {
            struct v4l2_buffer buf{};
            buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            buf.memory = V4L2_MEMORY_MMAP;
            buf.index = i;
            if (::ioctl(st.fd, VIDIOC_QUERYBUF, &buf) < 0) {
                err = "VIDIOC_QUERYBUF failed on " + video_dev;
                return false;  // RAII StreamState unmaps earlier slots and closes fd!
            }
            void* ptr = ::mmap(nullptr, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, st.fd, buf.m.offset);
            if (ptr == MAP_FAILED) {
                err = "mmap failed on " + video_dev;
                return false;
            }
            st.buffers[i] = {ptr, buf.length};
            if (::ioctl(st.fd, VIDIOC_QBUF, &buf) < 0) {
                err = "Initial VIDIOC_QBUF failed on " + video_dev;
                return false;
            }
        }
        bytes_per_line_out = st.bytes_per_line;
        streams_.emplace(video_dev, std::move(st));
        return true;
    }

    bool SetFreeRunningExposure(const std::string& video_dev, uint32_t vblank,
                                uint32_t exposure_lines, uint32_t analogue_gain, std::string& err) override {
        // On RP1-CFE, Mira220 exposure/vertical_blanking live on the sensor subdev (/dev/v4l-subdev*).
        // Order matters per Software/camera-comparison/preview/exposure.py:93-99:
        // write vertical_blanking BEFORE exposure when growing the window.
        auto sub_it = video_to_subdev_.find(video_dev);
        if (sub_it != video_to_subdev_.end() && !sub_it->second.empty()) {
            const std::string& subdev = sub_it->second;
            std::string cmd1 = "v4l2-ctl -d " + subdev +
                               " --set-ctrl=vertical_blanking=" + std::to_string(vblank) + " >/dev/null 2>&1";
            std::string cmd2 = "v4l2-ctl -d " + subdev +
                               " --set-ctrl=exposure=" + std::to_string(exposure_lines) + ",test_pattern=0 >/dev/null 2>&1";
            if (std::system(cmd1.c_str()) != 0 || std::system(cmd2.c_str()) != 0) {
                err = "Failed setting Mira220 vblank/exposure on " + subdev;
                return false;
            }
            // Note: AMS Mira220 hardware/driver has fixed 1x analog gain (mira220.c:
            // MIRA220_ANALOG_GAIN_MIN == MAX == 1). Shot gain > 1x is implemented via native
            // Y12P 12-bit capture + black-subtracted linear digital gain in PollAndDequeue.
            (void)analogue_gain;
            return true;
        }

        auto it = streams_.find(video_dev);
        if (it == streams_.end() || it->second.fd < 0) {
            err = "Stream not open for exposure control: " + video_dev;
            return false;
        }
        auto set_ctrl = [&](uint32_t id, int32_t val) {
            struct v4l2_control c{id, val};
            return ::ioctl(it->second.fd, VIDIOC_S_CTRL, &c) >= 0;
        };
        (void)set_ctrl(V4L2_CID_VBLANK, static_cast<int32_t>(vblank));
        (void)set_ctrl(V4L2_CID_EXPOSURE, static_cast<int32_t>(exposure_lines));
        if (analogue_gain > 0) {
            (void)set_ctrl(V4L2_CID_ANALOGUE_GAIN, static_cast<int32_t>(analogue_gain));
        }
        return true;
    }

    bool StreamOn(const std::string& video_dev, std::string& err) override {
        auto it = streams_.find(video_dev);
        if (it == streams_.end()) {
            err = "Stream not open: " + video_dev;
            return false;
        }
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (::ioctl(it->second.fd, VIDIOC_STREAMON, &type) < 0) {
            err = "VIDIOC_STREAMON failed on " + video_dev + ": " + std::strerror(errno);
            return false;
        }
        return true;
    }

    bool StreamOff(const std::string& video_dev) override {
        auto it = streams_.find(video_dev);
        if (it == streams_.end() || it->second.fd < 0) return true;
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        return ::ioctl(it->second.fd, VIDIOC_STREAMOFF, &type) >= 0;
    }

    bool DequeueFrame(const std::string& video_dev, int timeout_ms, V4L2BufferMeta& out) override {
        std::string ignored;
        return DequeueFrameEx(video_dev, timeout_ms, out, ignored) == DequeueStatus::kFrame;
    }

    DequeueStatus DequeueFrameEx(const std::string& video_dev, int timeout_ms,
                                 V4L2BufferMeta& out, std::string& err_out) override {
        err_out.clear();
        auto it = streams_.find(video_dev);
        if (it == streams_.end() || it->second.fd < 0) {
            err_out = "V4L2 stream not open: " + video_dev;
            return DequeueStatus::kError;
        }
        auto& st = it->second;

        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(std::max(0, timeout_ms));
        while (true) {
            int rem_ms = 0;
            if (timeout_ms > 0) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) return DequeueStatus::kTimeout;
                rem_ms = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
                if (rem_ms <= 0) rem_ms = 1;
            }
            struct pollfd pfd{st.fd, POLLIN, 0};
            const int pr = ::poll(&pfd, 1, rem_ms);
            if (pr < 0) {
                if (errno == EINTR) continue;
                err_out = "V4L2 poll failed on " + video_dev + ": " + std::strerror(errno);
                return DequeueStatus::kError;
            }
            if (pr == 0) return DequeueStatus::kTimeout;
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                err_out = "V4L2 poll error/hangup on " + video_dev;
                return DequeueStatus::kError;
            }
            if (!(pfd.revents & POLLIN)) return DequeueStatus::kTimeout;
            break;
        }

        struct v4l2_buffer buf{};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (::ioctl(st.fd, VIDIOC_DQBUF, &buf) < 0) {
            if (errno == EAGAIN) return DequeueStatus::kTimeout;
            err_out = "VIDIOC_DQBUF failed on " + video_dev + ": " + std::strerror(errno);
            return DequeueStatus::kError;
        }
        if (buf.index >= st.buffers.size()) {
            err_out = "VIDIOC_DQBUF returned out-of-range buffer index on " + video_dev;
            return DequeueStatus::kError;
        }

        const auto& slot = st.buffers[buf.index];
        if (buf.bytesused > slot.len) {
            (void)::ioctl(st.fd, VIDIOC_QBUF, &buf);
            err_out = "VIDIOC_DQBUF bytesused exceeds mmap buffer length on " + video_dev;
            return DequeueStatus::kError;
        }

        out.width = st.width;
        out.height = st.height;
        out.roi_y = st.roi_y;
        out.bytes_per_line = st.bytes_per_line;
        out.bytes_used = buf.bytesused;
        out.format = st.fmt;
        out.sequence = buf.sequence;
        out.timestamp_monotonic_ns =
            static_cast<int64_t>(buf.timestamp.tv_sec) * 1000000000LL +
            static_cast<int64_t>(buf.timestamp.tv_usec) * 1000LL;
        out.has_monotonic_flag =
            (buf.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
        out.has_error_flag = (buf.flags & V4L2_BUF_FLAG_ERROR) != 0;
        const uint32_t tsrc = buf.flags & V4L2_BUF_FLAG_TSTAMP_SRC_MASK;
        if (tsrc == V4L2_BUF_FLAG_TSTAMP_SRC_SOE) {
            out.tstamp_src = V4L2TstampSource::kSoe;
        } else if (tsrc == V4L2_BUF_FLAG_TSTAMP_SRC_EOF) {
            out.tstamp_src = V4L2TstampSource::kEof;
        } else {
            out.tstamp_src = V4L2TstampSource::kUnknown;
        }

        // Honest one-copy handoff before re-queuing mmap slot; bytes_used <= slot.len verified above.
        out.payload.resize(buf.bytesused);
        if (buf.bytesused > 0 && slot.ptr != nullptr) {
            std::memcpy(out.payload.data(), slot.ptr, buf.bytesused);
        }
        if (::ioctl(st.fd, VIDIOC_QBUF, &buf) < 0) {
            err_out = "VIDIOC_QBUF requeue failed on " + video_dev + ": " + std::strerror(errno);
            return DequeueStatus::kError;
        }
        return DequeueStatus::kFrame;
    }

    void CloseStream(const std::string& video_dev) override {
        auto it = streams_.find(video_dev);
        if (it == streams_.end()) return;
        it->second.Release();
        streams_.erase(it);
    }

private:
    std::unordered_map<std::string, StreamState> streams_;
    std::unordered_map<std::string, std::string> video_to_subdev_;
    std::unordered_map<std::string, uint32_t> video_to_roi_y_;
    std::unordered_map<std::string, MediaMiraInfo> media_info_cache_;
};
#endif

class StubFailClosedV4L2Ops final : public IV4L2DeviceOps {
public:
    int SetSensorCropSelection(const std::string&, SubdevCropRect&) override {
        return ENOTTY;
    }
    bool ConfigureMediaGraph(const std::string&, CapturePixelFormat,
                             uint32_t, uint32_t, uint32_t, std::string& err) override {
        err = "Linux V4L2 backend unavailable on this platform";
        return false;
    }
    bool OpenStream(const std::string&, CapturePixelFormat, uint32_t, uint32_t, uint32_t&, std::string& err) override {
        err = "Linux V4L2 backend unavailable on this platform";
        return false;
    }
    bool SetFreeRunningExposure(const std::string&, uint32_t, uint32_t, uint32_t, std::string& err) override {
        err = "Linux V4L2 backend unavailable on this platform";
        return false;
    }
    bool StreamOn(const std::string&, std::string& err) override {
        err = "Linux V4L2 backend unavailable on this platform";
        return false;
    }
    bool StreamOff(const std::string&) override { return true; }
    bool DequeueFrame(const std::string&, int, V4L2BufferMeta&) override { return false; }
    void CloseStream(const std::string&) override {}
};

class StubFailClosedI2COps final : public II2CDeviceOps {
public:
    bool WriteMira220SlaveSequence(int, uint8_t, std::string& err) override {
        err = "Linux I2C backend unavailable on this platform";
        return false;
    }
    bool ReadReg16(int, uint8_t, uint16_t, uint8_t&, std::string& err) override {
        err = "Linux I2C backend unavailable on this platform";
        return false;
    }
};

class StubFailClosedLockOps final : public ICameraLockOps {
public:
    bool AcquireExclusive(const std::string&, std::string& err) override {
        err = "POSIX camera flock unavailable on this platform";
        return false;
    }
    void Release() override {}
};

}  // namespace

std::unique_ptr<IV4L2DeviceOps> CreateLinuxV4L2Ops() {
#ifdef __linux__
    return std::make_unique<LinuxV4L2Ops>();
#else
    return std::make_unique<StubFailClosedV4L2Ops>();
#endif
}

std::unique_ptr<II2CDeviceOps> CreateLinuxI2COps() {
#ifdef __linux__
    return std::make_unique<LinuxI2COps>();
#else
    return std::make_unique<StubFailClosedI2COps>();
#endif
}

std::unique_ptr<ICameraLockOps> CreatePosixCameraLockOps() {
#ifdef __linux__
    return std::make_unique<PosixCameraLockOps>();
#else
    return std::make_unique<StubFailClosedLockOps>();
#endif
}

V4L2Mira220Backend::V4L2Mira220Backend(
    std::unique_ptr<IV4L2DeviceOps> v4l2_ops,
    std::unique_ptr<II2CDeviceOps> i2c_ops,
    std::unique_ptr<ICameraLockOps> lock_ops,
    std::string lock_path)
    : v4l2_ops_(v4l2_ops ? std::move(v4l2_ops) : CreateLinuxV4L2Ops()),
      i2c_ops_(i2c_ops ? std::move(i2c_ops) : CreateLinuxI2COps()),
      lock_ops_(lock_ops ? std::move(lock_ops) : CreatePosixCameraLockOps()),
      lock_path_(std::move(lock_path)) {}

V4L2Mira220Backend::~V4L2Mira220Backend() {
    Close();
}

void V4L2Mira220Backend::AssignDualMira220Roles(
    const PhysicalCameraWitness& low_bus,
    const PhysicalCameraWitness& high_bus,
    bool swap_cameras,
    PhysicalCameraWitness& cam0_out,
    PhysicalCameraWitness& cam1_out) {
    cam0_out = swap_cameras ? high_bus : low_bus;
    cam1_out = swap_cameras ? low_bus : high_bus;
    cam0_out.role = CameraRole::kCam0;
    cam1_out.role = CameraRole::kCam1;
}

bool V4L2Mira220Backend::DiscoverDualMira220Witnesses(
    PhysicalCameraWitness& cam0_out,
    PhysicalCameraWitness& cam1_out,
    std::string& error_out,
    bool swap_cameras) {
#ifdef __linux__
    std::vector<MediaMiraInfo> found;
    for (int i = 0; i < 8; ++i) {
        const std::string mdev = "/dev/media" + std::to_string(i);
        if (::access(mdev.c_str(), R_OK) != 0) continue;
        MediaMiraInfo info{};
        if (ProbeMediaMira220(mdev, info)) {
            found.push_back(std::move(info));
        }
    }
    if (found.size() < 2) {
        error_out = "Expected 2 Mira220 cameras on /dev/media*, found " + std::to_string(found.size());
        return false;
    }
    std::sort(found.begin(), found.end(), [](const MediaMiraInfo& a, const MediaMiraInfo& b) {
        return a.i2c_bus < b.i2c_bus;
    });

    PhysicalCameraWitness low_w{};
    low_w.i2c_bus = found[0].i2c_bus;
    low_w.i2c_addr = 0x54;
    low_w.video_device = found[0].video_dev;
    low_w.media_device = found[0].media_dev;
    low_w.module_id = found[0].entity_name;
    low_w.witness_verified = true;

    PhysicalCameraWitness high_w{};
    high_w.i2c_bus = found[1].i2c_bus;
    high_w.i2c_addr = 0x54;
    high_w.video_device = found[1].video_dev;
    high_w.media_device = found[1].media_dev;
    high_w.module_id = found[1].entity_name;
    high_w.witness_verified = true;

    AssignDualMira220Roles(low_w, high_w, swap_cameras, cam0_out, cam1_out);
    return true;
#else
    (void)cam0_out;
    (void)cam1_out;
    (void)swap_cameras;
    error_out = "Mira220 media discovery requires Linux";
    return false;
#endif
}

bool ValidateMira220VerticalRoi(uint32_t roi_y, uint32_t roi_h, std::string* err) {
    if (roi_h < kMira220MinRoiHeight || roi_h > kMira220Height ||
        (roi_h % kMira220RoiHeightStep) != 0u) {
        if (err) {
            *err = "Invalid Mira220 roi_h=" + std::to_string(roi_h) +
                   " (must be in [64, 1400] and divisible by 4)";
        }
        return false;
    }
    if ((roi_y % kMira220RoiYStep) != 0u) {
        if (err) {
            *err = "Invalid Mira220 roi_y=" + std::to_string(roi_y) + " (must be even)";
        }
        return false;
    }
    if (static_cast<uint64_t>(roi_y) + static_cast<uint64_t>(roi_h) > kMira220Height) {
        if (err) {
            *err = "Invalid Mira220 vertical ROI: roi_y (" + std::to_string(roi_y) +
                   ") + roi_h (" + std::to_string(roi_h) + ") exceeds 1400";
        }
        return false;
    }
    return true;
}

bool V4L2Mira220Backend::SetVerticalRoi(uint32_t roi_y, uint32_t roi_h, std::string* err) {
    return SetVerticalRoi(roi_y, roi_y, roi_h, err);
}

bool V4L2Mira220Backend::SetVerticalRoi(uint32_t cam0_roi_y, uint32_t cam1_roi_y, uint32_t roi_h, std::string* err) {
    if (!ValidateMira220VerticalRoi(cam0_roi_y, roi_h, err) ||
        !ValidateMira220VerticalRoi(cam1_roi_y, roi_h, err)) {
        return false;
    }
    roi_h_ = roi_h;
    cam0_roi_y_ = cam0_roi_y;
    cam1_roi_y_ = cam1_roi_y;
    return true;
}

bool V4L2Mira220Backend::ConfigureCameraMediaAndCrop(
    const PhysicalCameraWitness& cam,
    CapturePixelFormat fmt,
    uint32_t roi_y,
    std::string& error_out) {

    if (!ValidateMira220VerticalRoi(roi_y, roi_h_, &error_out)) {
        return false;
    }
    const bool is_default_full = (roi_y == 0u && roi_h_ == kMira220Height);
    SubdevCropRect rect{};
    rect.left = static_cast<int32_t>(kMira220PixelArrayLeft);
    rect.top = static_cast<int32_t>(kMira220PixelArrayTop + roi_y);
    rect.width = kMira220Width;
    rect.height = roi_h_;

    const int rc = v4l2_ops_->SetSensorCropSelection(cam.media_device, rect);
    if (rc != 0) {
        if (!(is_default_full && (rc == ENOTTY || rc == EINVAL))) {
            error_out = "VIDIOC_SUBDEV_S_SELECTION failed on " + cam.media_device +
                        " (roi_y=" + std::to_string(roi_y) + ", roi_h=" + std::to_string(roi_h_) +
                        ", errno=" + std::to_string(rc) +
                        "; patched mira220.ko with .set_selection is required for vertical ROI)";
            return false;
        }
    } else if (!is_default_full) {
        if (rect.left != static_cast<int32_t>(kMira220PixelArrayLeft) ||
            rect.top != static_cast<int32_t>(kMira220PixelArrayTop + roi_y) ||
            rect.width != kMira220Width ||
            rect.height != roi_h_) {
            error_out = "VIDIOC_SUBDEV_S_SELECTION returned mismatched crop rectangle on " +
                        cam.media_device + " (got top=" + std::to_string(rect.top) +
                        " height=" + std::to_string(rect.height) + ", expected top=" +
                        std::to_string(kMira220PixelArrayTop + roi_y) +
                        " height=" + std::to_string(roi_h_) + ")";
            return false;
        }
    }

    return v4l2_ops_->ConfigureMediaGraph(cam.media_device, fmt, kMira220Width, roi_h_, roi_y, error_out);
}

bool V4L2Mira220Backend::ValidateBufferMeta(
    const V4L2BufferMeta& meta,
    CapturePixelFormat expected_fmt,
    bool has_prev_seq,
    uint32_t prev_seq,
    std::string& error_out,
    uint32_t expected_height) {

    if (!ValidateMira220VerticalRoi(0u, expected_height, &error_out)) {
        return false;
    }
    if (meta.width != kMira220Width || meta.height != expected_height) {
        error_out = "Unexpected frame geometry (expected " + std::to_string(kMira220Width) + "x" +
                    std::to_string(expected_height) + ", got " + std::to_string(meta.width) + "x" +
                    std::to_string(meta.height) + ")";
        return false;
    }
    if ((meta.roi_y % kMira220RoiYStep) != 0u ||
        static_cast<uint64_t>(meta.roi_y) + static_cast<uint64_t>(meta.height) > kMira220Height) {
        error_out = "Invalid V4L2 buffer roi_y=" + std::to_string(meta.roi_y) +
                    " for height=" + std::to_string(meta.height);
        return false;
    }
    if (meta.format != expected_fmt) {
        error_out = "Pixel format mismatch";
        return false;
    }
    const uint32_t min_stride = ExpectedMinBytesPerLine(expected_fmt, meta.width);
    if (meta.bytes_per_line < min_stride || (meta.bytes_per_line % 16u) != 0) {
        error_out = "Invalid bytesperline (must be >= expected and 16-byte aligned)";
        return false;
    }
    const uint64_t min_bytes = static_cast<uint64_t>(meta.bytes_per_line) * static_cast<uint64_t>(expected_height);
    if (meta.bytes_used < min_bytes ||
        meta.payload.size() < min_bytes ||
        static_cast<uint64_t>(meta.bytes_used) > meta.payload.size()) {
        error_out = "Invalid/truncated V4L2 buffer (bytesused out of bounds for geometry or payload)";
        return false;
    }
    if (!meta.has_monotonic_flag) {
        error_out = "Missing V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC";
        return false;
    }
    if (meta.has_error_flag) {
        error_out = "V4L2_BUF_FLAG_ERROR set on dequeued frame";
        return false;
    }
    if (has_prev_seq && meta.sequence <= prev_seq) {
        error_out = "Non-monotonic V4L2 sequence counter";
        return false;
    }
    return true;
}

bool V4L2Mira220Backend::OpenAndCommission(
    const PhysicalCameraWitness& cam0,
    const PhysicalCameraWitness& cam1,
    std::string& error_out) {

    if (cam0.role != CameraRole::kCam0 || cam1.role != CameraRole::kCam1) {
        error_out = "Physical commissioning requires distinct CAM0 and CAM1 roles";
        return false;
    }
    if (!cam0.witness_verified || !cam1.witness_verified) {
        error_out = "Physical-witness commissioning check not verified for both CAM0 and CAM1";
        return false;
    }
    if (cam0.i2c_bus < 0 || cam1.i2c_bus < 0 || cam0.i2c_bus == cam1.i2c_bus) {
        error_out = "CAM0 and CAM1 must map to distinct valid I2C buses";
        return false;
    }
    if (cam0.video_device.empty() || cam1.video_device.empty() || cam0.video_device == cam1.video_device) {
        error_out = "CAM0 and CAM1 must map to distinct video devices";
        return false;
    }

    if (!lock_held_) {
        if (!lock_ops_->AcquireExclusive(lock_path_, error_out)) {
            return false;
        }
        lock_held_ = true;
    }

    cam0_ = cam0;
    cam1_ = cam1;
    commissioned_ = true;
    has_seq_[0] = has_seq_[1] = false;
    last_seq_[0] = last_seq_[1] = 0;
    return true;
}

bool V4L2Mira220Backend::SwitchOneCameraToSlave(const PhysicalCameraWitness& cam, std::string& error_out) {
    // Rev 3.1 §6 C1: Wait >= 1 free-running frame AFTER VIDIOC_STREAMON before I2C slave switch!
    const size_t idx = (cam.role == CameraRole::kCam0) ? 0 : 1;
    V4L2BufferMeta warmup{};
    std::string dq_err;
    const DequeueStatus ws = v4l2_ops_->DequeueFrameEx(cam.video_device, 500, warmup, dq_err);
    if (ws != DequeueStatus::kFrame) {
        error_out = "Camera " + cam.video_device +
                    (ws == DequeueStatus::kError
                         ? (" V4L2 warmup error: " + dq_err)
                         : " produced no warmup free-running frame before slave switch");
        return false;
    }
    if (!ValidateBufferMeta(warmup, active_format_, false, 0, error_out, roi_h_)) return false;
    if (warmup.roi_y != ActiveRoiY(cam.role)) {
        error_out = "Camera " + cam.video_device + " warmup roi_y disagrees with configured crop";
        return false;
    }
    has_seq_[idx] = true;
    last_seq_[idx] = warmup.sequence;

    if (!i2c_ops_->WriteMira220SlaveSequence(cam.i2c_bus, cam.i2c_addr, error_out)) {
        return false;
    }
    uint8_t status_reg = 0xFF;
    if (!i2c_ops_->ReadReg16(cam.i2c_bus, cam.i2c_addr, kMira220RegSlaveStatus, status_reg, error_out)) {
        return false;
    }
    if ((status_reg & kMira220SlaveVerifyMask) != 0) {
        error_out = "Mira220 slave-mode verify failed on bus " + std::to_string(cam.i2c_bus) +
                    " (reg 0x1001 & 0x41 != 0)";
        return false;
    }
    // Drain any in-flight free-running startup frames until quiet!
    V4L2BufferMeta drain{};
    int drained = 0;
    while (drained < 16) {
        const DequeueStatus ds = v4l2_ops_->DequeueFrameEx(cam.video_device, 30, drain, dq_err);
        if (ds == DequeueStatus::kError) {
            error_out = "Camera " + cam.video_device + " V4L2 error during slave drain: " + dq_err;
            return false;
        }
        if (ds == DequeueStatus::kTimeout) break;
        ++drained;
        has_seq_[idx] = true;
        last_seq_[idx] = drain.sequence;
    }
    // Confirm free-running watchdog quiet: if still streaming continuously or errored after drain, fail!
    const DequeueStatus qs = v4l2_ops_->DequeueFrameEx(cam.video_device, 40, drain, dq_err);
    if (qs == DequeueStatus::kError) {
        error_out = "Camera " + cam.video_device + " V4L2 error during quiet verify: " + dq_err;
        return false;
    }
    if (qs == DequeueStatus::kFrame) {
        error_out = "Camera " + cam.video_device + " did not stop free-running after slave switch";
        return false;
    }
    return true;
}

bool V4L2Mira220Backend::RepackRaw12PToTight(
    const uint8_t* src,
    uint32_t width,
    uint32_t height,
    uint32_t bytes_per_line,
    std::vector<uint8_t>& out_tight) {

    if (!src || width == 0 || height == 0 || (width % 2u) != 0u) {
        return false;
    }
    const size_t row_bytes = (static_cast<size_t>(width) * 3u) / 2u;
    if (bytes_per_line < row_bytes) {
        return false;
    }
    out_tight.resize(row_bytes * static_cast<size_t>(height));
    if (bytes_per_line == row_bytes) {
        std::memcpy(out_tight.data(), src, out_tight.size());
    } else {
        for (uint32_t y = 0; y < height; ++y) {
            std::memcpy(
                out_tight.data() + static_cast<size_t>(y) * row_bytes,
                src + static_cast<size_t>(y) * static_cast<size_t>(bytes_per_line),
                row_bytes);
        }
    }
    return true;
}

bool V4L2Mira220Backend::UnpackRaw12PToScaledGrey8(
    const uint8_t* src,
    uint32_t width,
    uint32_t height,
    uint32_t bytes_per_line,
    uint32_t digital_gain,
    std::vector<uint8_t>& out_grey8,
    int* pedestal12_out) {

    if (!src || width == 0 || height == 0 || (width % 2u) != 0) {
        return false;
    }
    const uint32_t min_stride = (width * 3u) / 2u;
    if (bytes_per_line < min_stride) {
        return false;
    }
    const int gain = static_cast<int>(std::clamp<uint32_t>(digital_gain, 1u, 16u));

    // Estimate 12-bit dark pedestal cleanly as the 25th percentile over a strided grid (~8k samples).
    // Golf balls occupy < 3% of pixels even in multi-flash frames, so p25 tracks the exact sensor
    // dark pedestal + any residual NIR floor while running in < 0.1 ms on Pi 5.
    std::vector<uint16_t> samples;
    samples.reserve(((height + 15u) / 16u) * ((width + 15u) / 16u));
    for (uint32_t y = 0; y < height; y += 16u) {
        const uint8_t* row = src + static_cast<size_t>(y) * bytes_per_line;
        for (uint32_t x = 0; x + 1u < width; x += 16u) {
            const uint8_t* p = row + (x / 2u) * 3u;
            const uint16_t v0 = static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 4) | (p[2] & 0x0Fu));
            samples.push_back(v0);
        }
    }
    int ped12 = 230;
    if (!samples.empty()) {
        const size_t q25 = samples.size() / 4u;
        std::nth_element(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(q25), samples.end());
        ped12 = static_cast<int>(samples[q25]);
    }
    if (pedestal12_out) {
        *pedestal12_out = ped12;
    }

    // Unpack Y12P -> 8-bit with black-level subtraction, linear digital gain, and +12 DN dark floor:
    //   dst8 = clamp(round((raw12 - ped12) * gain / 16) + 12, 0, 255)
    constexpr int kDarkFloorDn = 12;
    out_grey8.resize(static_cast<size_t>(width) * static_cast<size_t>(height));
    const uint32_t pairs = width / 2u;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* s = src + static_cast<size_t>(y) * bytes_per_line;
        uint8_t* d = out_grey8.data() + static_cast<size_t>(y) * width;
        for (uint32_t i = 0; i < pairs; ++i) {
            const uint8_t b0 = s[0];
            const uint8_t b1 = s[1];
            const uint8_t b2 = s[2];
            s += 3;

            const int r0 = (static_cast<int>(b0) << 4) | (b2 & 0x0F);
            const int r1 = (static_cast<int>(b1) << 4) | ((b2 >> 4) & 0x0F);
            const int v0 = (((r0 - ped12) * gain + 8) >> 4) + kDarkFloorDn;
            const int v1 = (((r1 - ped12) * gain + 8) >> 4) + kDarkFloorDn;
            d[2u * i]      = static_cast<uint8_t>(std::clamp(v0, 0, 255));
            d[2u * i + 1u] = static_cast<uint8_t>(std::clamp(v1, 0, 255));
        }
    }
    return true;
}

bool V4L2Mira220Backend::EnterSlaveTriggeredMode(std::string& error_out) {
    if (!commissioned_) {
        error_out = "Cameras must be commissioned before entering slave mode";
        return false;
    }
    v4l2_ops_->CloseStream(cam0_.video_device);
    v4l2_ops_->CloseStream(cam1_.video_device);

    // AMS Mira220 has fixed 1x hardware analog gain (mira220.c). When shot_analogue_gain_ >= 2,
    // capture native 12-bit packed RAW (Y12_1X12 / Y12P) in slave mode and unpack cleanly with
    // black-subtracted linear digital gain into 8-bit kGrey8 (eliminates 8-bit posterization at
    // motion-frozen 9 A x 9-15 us flashes). When gain is 0 or 1, stay in native RAW8 passthrough.
    slave_raw12_unpack_ = (shot_analogue_gain_ >= 2u);
    active_format_ = slave_raw12_unpack_ ? CapturePixelFormat::kRaw12P : CapturePixelFormat::kGrey8;
    uint32_t stride0 = 0, stride1 = 0;
    if (!ConfigureCameraMediaAndCrop(cam0_, active_format_, cam0_roi_y_, error_out) ||
        !ConfigureCameraMediaAndCrop(cam1_, active_format_, cam1_roi_y_, error_out) ||
        !v4l2_ops_->OpenStream(cam0_.video_device, active_format_, kMira220Width, roi_h_, stride0, error_out) ||
        !v4l2_ops_->OpenStream(cam1_.video_device, active_format_, kMira220Width, roi_h_, stride1, error_out)) {
        v4l2_ops_->CloseStream(cam0_.video_device);
        v4l2_ops_->CloseStream(cam1_.video_device);
        slave_raw12_unpack_ = false;
        mode_ = CameraOperatingMode::kClosed;
        return false;
    }
    if (!v4l2_ops_->StreamOn(cam0_.video_device, error_out) ||
        !v4l2_ops_->StreamOn(cam1_.video_device, error_out)) {
        v4l2_ops_->CloseStream(cam0_.video_device);
        v4l2_ops_->CloseStream(cam1_.video_device);
        slave_raw12_unpack_ = false;
        mode_ = CameraOperatingMode::kClosed;
        return false;
    }

    // Full sequence & epoch reset on stream restart so stale pre-restart sequence numbers
    // never leak into post-restart monotonic checks or DrainToIdle baselines.
    has_seq_[0] = has_seq_[1] = false;
    last_seq_[0] = last_seq_[1] = 0;
    ++stream_epoch_;
    if (!SwitchOneCameraToSlave(cam0_, error_out) || !SwitchOneCameraToSlave(cam1_, error_out)) {
        v4l2_ops_->CloseStream(cam0_.video_device);
        v4l2_ops_->CloseStream(cam1_.video_device);
        slave_raw12_unpack_ = false;
        mode_ = CameraOperatingMode::kClosed;
        return false;
    }

    mode_ = CameraOperatingMode::kSlaveTriggeredRaw8;
    return true;
}

bool V4L2Mira220Backend::EnterFreeRunningMode(
    CapturePixelFormat format,
    uint32_t exposure_us,
    uint32_t analogue_gain,
    std::string& error_out) {

    if (!commissioned_) {
        error_out = "Cameras must be commissioned before entering free-running mode";
        return false;
    }
    v4l2_ops_->CloseStream(cam0_.video_device);
    v4l2_ops_->CloseStream(cam1_.video_device);

    slave_raw12_unpack_ = false;
    active_format_ = format;
    uint32_t stride0 = 0, stride1 = 0;
    if (!ConfigureCameraMediaAndCrop(cam0_, format, cam0_roi_y_, error_out) ||
        !ConfigureCameraMediaAndCrop(cam1_, format, cam1_roi_y_, error_out) ||
        !v4l2_ops_->OpenStream(cam0_.video_device, format, kMira220Width, roi_h_, stride0, error_out) ||
        !v4l2_ops_->OpenStream(cam1_.video_device, format, kMira220Width, roi_h_, stride1, error_out)) {
        v4l2_ops_->CloseStream(cam0_.video_device);
        v4l2_ops_->CloseStream(cam1_.video_device);
        mode_ = CameraOperatingMode::kClosed;
        return false;
    }

    // Exact Mira220 sensor-unit conversion (mira220.c MIRA220_MIN_VBLANK_MARGIN = 11):
    // row = 304 / 38.4 us, offset = 18.095 us, active height = roi_h_, minimum_blank = 18, margin = 11.
    const double row_us = 304.0 / 38.4;
    const double raw_lines = (static_cast<double>(exposure_us) - 18.095) / row_us;
    const uint32_t exposure_lines = static_cast<uint32_t>(std::max<double>(1.0, std::floor(raw_lines + 0.5)));
    const int64_t needed_vblank = static_cast<int64_t>(exposure_lines) + 11 - static_cast<int64_t>(roi_h_);
    const uint32_t vblank = static_cast<uint32_t>(std::max<int64_t>(18, needed_vblank));
    if (!v4l2_ops_->SetFreeRunningExposure(cam0_.video_device, vblank, exposure_lines, analogue_gain, error_out) ||
        !v4l2_ops_->SetFreeRunningExposure(cam1_.video_device, vblank, exposure_lines, analogue_gain, error_out) ||
        !v4l2_ops_->StreamOn(cam0_.video_device, error_out) ||
        !v4l2_ops_->StreamOn(cam1_.video_device, error_out)) {
        v4l2_ops_->CloseStream(cam0_.video_device);
        v4l2_ops_->CloseStream(cam1_.video_device);
        mode_ = CameraOperatingMode::kClosed;
        return false;
    }

    has_seq_[0] = has_seq_[1] = false;
    last_seq_[0] = last_seq_[1] = 0;
    ++stream_epoch_;
    mode_ = (format == CapturePixelFormat::kRaw12P)
        ? CameraOperatingMode::kFreeRunningRaw12Cal
        : CameraOperatingMode::kFreeRunningPreview;
    return true;
}

bool V4L2Mira220Backend::ResynchronizeToKnownIdle(bool full_stream_reset, std::string& error_out) {
    if (full_stream_reset) {
        return EnterSlaveTriggeredMode(error_out);
    }
    uint32_t s0 = 0, s1 = 0;
    return DrainToIdle(150, s0, s1, error_out);
}

bool V4L2Mira220Backend::DrainToIdle(
    int max_drain_ms,
    uint32_t& seq0_base_out,
    uint32_t& seq1_base_out,
    std::string& error_out) {

    if (mode_ != CameraOperatingMode::kSlaveTriggeredRaw8) {
        error_out = "DrainToIdle requires slave triggered RAW8 mode";
        return false;
    }
    const int step_ms = std::max(5, max_drain_ms / 10);
    V4L2BufferMeta dummy{};
    std::string dq_err;
    bool quiet = false;
    for (int i = 0; i < 10; ++i) {
        bool any = false;
        const DequeueStatus s0 = v4l2_ops_->DequeueFrameEx(cam0_.video_device, step_ms, dummy, dq_err);
        if (s0 == DequeueStatus::kError) {
            error_out = "CAM0 V4L2 error during DrainToIdle: " + dq_err;
            return false;
        }
        if (s0 == DequeueStatus::kFrame) {
            has_seq_[0] = true;
            last_seq_[0] = dummy.sequence;
            any = true;
        }
        const DequeueStatus s1 = v4l2_ops_->DequeueFrameEx(cam1_.video_device, step_ms, dummy, dq_err);
        if (s1 == DequeueStatus::kError) {
            error_out = "CAM1 V4L2 error during DrainToIdle: " + dq_err;
            return false;
        }
        if (s1 == DequeueStatus::kFrame) {
            has_seq_[1] = true;
            last_seq_[1] = dummy.sequence;
            any = true;
        }
        if (!any) {
            quiet = true;
            break;
        }
    }
    if (!quiet) {
        error_out = "Cameras did not settle to known-idle during DrainToIdle (continuous frames)";
        return false;
    }
    seq0_base_out = last_seq_[0];
    seq1_base_out = last_seq_[1];
    return true;
}

bool V4L2Mira220Backend::PollAndDequeue(CameraRole role, int timeout_ms, RawFrame& frame_out) {
    frame_out = RawFrame{};
    frame_out.role = role;
    const auto& cam = (role == CameraRole::kCam0) ? cam0_ : cam1_;
    const size_t idx = (role == CameraRole::kCam0) ? 0 : 1;

    V4L2BufferMeta meta{};
    std::string dq_err;
    const DequeueStatus status = v4l2_ops_->DequeueFrameEx(cam.video_device, timeout_ms, meta, dq_err);
    if (status == DequeueStatus::kTimeout) {
        return false;
    }
    if (status == DequeueStatus::kError) {
        frame_out.valid = false;
        frame_out.error = dq_err.empty() ? "V4L2 dequeue error" : dq_err;
        return true;  // Transport/device error surfaced immediately as invalid frame!
    }
    std::string err;
    const uint32_t active_roi_y = ActiveRoiY(role);
    if (!ValidateBufferMeta(meta, active_format_, has_seq_[idx], last_seq_[idx], err, roi_h_)) {
        frame_out.valid = false;
        frame_out.error = err;
        return true;  // frame arrived, but integrity check failed -> caller triggers resync!
    }
    if (meta.roi_y != active_roi_y) {
        frame_out.valid = false;
        frame_out.error = "Dequeued V4L2 buffer roi_y (" + std::to_string(meta.roi_y) +
                          ") disagrees with active camera roi_y (" + std::to_string(active_roi_y) + ")";
        return true;
    }

    has_seq_[idx] = true;
    last_seq_[idx] = meta.sequence;

    frame_out.width = meta.width;
    frame_out.height = meta.height;
    frame_out.roi_y = meta.roi_y;
    frame_out.sequence = meta.sequence;
    frame_out.timestamp_monotonic_ns = meta.timestamp_monotonic_ns;
    frame_out.tstamp_src = meta.tstamp_src;

    frame_out.raw12_tight.clear();
    frame_out.pedestal12 = -1;
    frame_out.digital_gain = 1;
    frame_out.is_linear = true;  // Direct V4L2/CFE raw sensor path (no ISP gamma)

    if (slave_raw12_unpack_ && meta.format == CapturePixelFormat::kRaw12P) {
        std::vector<uint8_t> grey8;
        int ped12 = -1;
        if (!UnpackRaw12PToScaledGrey8(
                meta.payload.data(), meta.width, meta.height, meta.bytes_per_line,
                shot_analogue_gain_, grey8, &ped12)) {
            frame_out.valid = false;
            frame_out.error = "Failed unpacking slave Y12P buffer to scaled GREY8";
            return true;
        }
        if (retain_raw12_) {
            if (!RepackRaw12PToTight(
                    meta.payload.data(), meta.width, meta.height, meta.bytes_per_line,
                    frame_out.raw12_tight)) {
                frame_out.raw12_tight.clear();
            }
        }
        frame_out.bit_depth = 12;
        frame_out.pedestal12 = ped12;
        frame_out.digital_gain = shot_analogue_gain_;
        frame_out.bytes_per_line = meta.width;
        frame_out.bytes_used = static_cast<uint32_t>(grey8.size());
        frame_out.format = CapturePixelFormat::kGrey8;
        frame_out.data = std::move(grey8);
    } else {
        frame_out.bit_depth = (meta.format == CapturePixelFormat::kRaw12P) ? 12u : 8u;
        frame_out.bytes_per_line = meta.bytes_per_line;
        frame_out.bytes_used = meta.bytes_used;
        frame_out.format = meta.format;
        frame_out.data = std::move(meta.payload);
    }
    frame_out.valid = true;
    return true;
}

void V4L2Mira220Backend::Close() {
    if (commissioned_) {
        v4l2_ops_->CloseStream(cam0_.video_device);
        v4l2_ops_->CloseStream(cam1_.video_device);
    }
    if (lock_held_) {
        lock_ops_->Release();
        lock_held_ = false;
    }
    commissioned_ = false;
    has_seq_[0] = has_seq_[1] = false;
    last_seq_[0] = last_seq_[1] = 0;
    slave_raw12_unpack_ = false;
    mode_ = CameraOperatingMode::kClosed;
}

}  // namespace golf_sim::v4
