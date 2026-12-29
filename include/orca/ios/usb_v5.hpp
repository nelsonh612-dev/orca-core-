// Orca Core — IOS's USB v5 interfaces (/dev/usb/ven and /dev/usb/hid on IOS58 and
// later), with no USB device attached: what a game or homebrew finds on a console
// with nothing plugged into its USB ports. Behaviour as Dolphin's USBV5ResourceManager
// (IOS/USB/USBV5.cpp, studied and followed) with an empty device list:
//   ioctl 0 GETVERSION       -> writes 0x00050001 to the 0x20-byte output
//   ioctl 1 GETDEVICECHANGE  -> the first one is answered at once (no devices: 0
//                               entries); later ones stay pending (no device ever
//                               arrives) until SHUTDOWN answers them
//   ioctl 2 SHUTDOWN         -> answers a pending GETDEVICECHANGE, then itself
//   ioctl 6 ATTACHFINISH     -> success
// Anything addressed to a device (parameters, transfers) has no device to go to:
// IPC_EINVAL, as Dolphin answers for an unknown device id.
#pragma once
#include "orca/ios/kernel.hpp"

#include <optional>

namespace orca::ios {

class UsbV5NoDevices final : public Device {
public:
    explicit UsbV5NoDevices(std::string path) : Device(std::move(path)) {}
    Result open(Kernel& k, const Request& r, const std::string& path, u32 mode) override;
    Result close(Kernel& k, const Request& r) override;
    Result ioctl(Kernel& k, const Request& r, u32 number, IoVector in, IoVector out) override;
    Result ioctlv(Kernel& k, const Request& r, u32 number, std::span<const IoVector> in, std::span<const IoVector> io) override;

private:
    bool reported_{false};          // the device list was sent once
    std::optional<u32> change_hook_; // a pending GETDEVICECHANGE
};

} // namespace orca::ios
