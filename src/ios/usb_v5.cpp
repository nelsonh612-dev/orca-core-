#include "orca/ios/usb_v5.hpp"

namespace orca::ios {

namespace {
constexpr u32 kGetVersion = 0, kGetDeviceChange = 1, kShutdown = 2, kAttachFinish = 6;
constexpr u32 kVersion = 0x00050001U;
} // namespace

Result UsbV5NoDevices::open(Kernel& k, const Request&, const std::string&, u32) {
    // /dev/usb/hid is the v5 interface only on IOS57/58/59; on older IOS it is v4
    const u32 v = k.version();
    if (path() == "/dev/usb/hid" && v != 0U && v != 57U && v != 58U && v != 59U)
        return Result::stop("IOS" + std::to_string(v) + " /dev/usb/hid (USB v4): not emulated yet");
    return Result::reply(err::kOk, kDefaultReplyTicks);
}

Result UsbV5NoDevices::close(Kernel& k, const Request&) {
    if (change_hook_) { // as SHUTDOWN: the pending request is answered first
        k.reply(*change_hook_, err::kOk, 0);
        change_hook_.reset();
    }
    return Result::reply(err::kOk, kDefaultReplyTicks);
}

Result UsbV5NoDevices::ioctl(Kernel& k, const Request& r, u32 number, IoVector in, IoVector out) {
    switch (number) {
    case kGetVersion:
        if (in.address != 0U || in.size != 0U || out.address == 0U || out.size != 0x20U) return Result::reply(err::kInvalid, kDefaultReplyTicks);
        if (!k.write32(out.address, kVersion)) return Result::stop("IOS " + path() + ": GETVERSION output is not in RAM");
        return Result::reply(err::kOk, kDefaultReplyTicks);
    case kGetDeviceChange:
        if (out.size != 0x180U || change_hook_) return Result::reply(err::kInvalid, kDefaultReplyTicks);
        if (!reported_) {
            reported_ = true;
            return Result::reply(0, kDefaultReplyTicks); // the list: no devices
        }
        change_hook_ = r.address; // answered on SHUTDOWN (no device arrives)
        return Result::deferred();
    case kShutdown:
        if (in.address != 0U || in.size != 0U || out.address != 0U || out.size != 0U) return Result::reply(err::kInvalid, kDefaultReplyTicks);
        if (change_hook_) {
            k.reply(*change_hook_, err::kOk, 0);
            change_hook_.reset();
        }
        return Result::reply(err::kOk, kDefaultReplyTicks);
    case kAttachFinish:
        return Result::reply(err::kOk, kDefaultReplyTicks);
    default:
        // parameters, alternate settings, suspend/resume, cancel: all name a device,
        // and there is none
        return Result::reply(err::kInvalid, kDefaultReplyTicks);
    }
}

Result UsbV5NoDevices::ioctlv(Kernel&, const Request&, u32, std::span<const IoVector>, std::span<const IoVector>) {
    return Result::reply(err::kInvalid, kDefaultReplyTicks); // transfers: no device
}

} // namespace orca::ios
