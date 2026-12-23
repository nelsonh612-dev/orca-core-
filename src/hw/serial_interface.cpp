#include "orca/hw/serial_interface.hpp"

#include <algorithm>
#include <cstdio>

namespace orca::hw {

std::vector<u8> StandardController::status_bytes() const {
    const auto b0 = static_cast<u8>(((state.buttons >> 8U) & 0x1FU) | (need_origin ? 0x20U : 0U));
    const auto b1 = static_cast<u8>(0x80U | (state.buttons & 0x7FU));
    return {b0, b1, state.stick_x, state.stick_y, state.cstick_x, state.cstick_y, state.trigger_l, state.trigger_r};
}

std::optional<std::vector<u8>> StandardController::transfer(const std::vector<u8>& out, std::string& error) {
    if (out.empty()) { error = "SI pad: empty command"; return std::nullopt; }
    char buf[96];
    switch (out[0]) {
    case 0x00: case 0xFF:
        // Dolphin ISIDevice::CreateStatusResponse: the first 3 bytes of the big-endian
        // device id SI_GC_CONTROLLER (0x09000000): 09 00 00
        return std::vector<u8>{0x09, 0x00, 0x00};
    case 0x40: { // Dolphin CMD_DIRECT: GetData in the current analog mode
        u32 hi = 0, lo = 0;
        (void)get_data(hi, lo);
        std::vector<u8> r(8);
        for (unsigned i = 0; i < 4; ++i) {
            r[i] = static_cast<u8>(hi >> (24U - 8U * i));
            r[i + 4U] = static_cast<u8>(lo >> (24U - 8U * i));
        }
        return r;
    }
    case 0x1D: // Dolphin CMD_SET_GAME_ID: no response
        return std::vector<u8>{};
    case 0x41: case 0x42: {
        if (out[0] == 0x42) { origin = state; }
        need_origin = false;
        const PadState saved = state;
        state = origin;
        std::vector<u8> r = status_bytes();
        state = saved;
        r.push_back(0); r.push_back(0); // analog A/B (absent on retail controllers)
        return r;
    }
    default:
        std::snprintf(buf, sizeof buf, "SI pad: command 0x%02X not implemented", out[0]);
        error = buf;
        return std::nullopt;
    }
}

// Dolphin CSIDevice_GCController::GetData: MapPadStatus for the high word, the
// low word packed by analog mode.
bool StandardController::get_data(u32& hi, u32& lo) {
    const std::vector<u8> b = status_bytes();
    hi = (u32{b[0]} << 24U) | (u32{b[1]} << 16U) | (u32{b[2]} << 8U) | b[3];
    const u32 cx = state.cstick_x, cy = state.cstick_y, tl = state.trigger_l, tr = state.trigger_r;
    const u32 aa = 0, ab = 0; // analog A/B: none on retail controllers
    switch (analog_mode) {
    case 1: lo = (ab >> 4U) | ((aa >> 4U) << 4U) | (tr << 8U) | (tl << 16U) | ((cy >> 4U) << 24U) | ((cx >> 4U) << 28U); break;
    case 2: lo = ab | (aa << 8U) | ((tr >> 4U) << 16U) | ((tl >> 4U) << 20U) | ((cy >> 4U) << 24U) | ((cx >> 4U) << 28U); break;
    case 3: lo = tr | (tl << 8U) | (cy << 16U) | (cx << 24U); break;
    case 4: lo = ab | (aa << 8U) | (cy << 16U) | (cx << 24U); break;
    case 0: case 5: case 6: case 7:
        lo = (ab >> 4U) | ((aa >> 4U) << 4U) | ((tr >> 4U) << 8U) | ((tl >> 4U) << 12U) | (cy << 16U) | (cx << 24U);
        break;
    default: lo = 0; break; // other modes: Dolphin packs nothing
    }
    return true;
}

// Dolphin CSIDevice_GCController::SendCommand: 0x40 sets the motor and, when
// the channel is not being polled, the analog mode; 0x00 is ignored.
bool StandardController::send_command(u32 command, bool poll, std::string& error) {
    const u32 cmd = (command >> 16U) & 0xFFU;
    if (cmd == 0x40U) {
        // UCommand: parameter1 = bits 0-7 (0 stop, 1 rumble, 2 stop hard), parameter2 = bits 8-15 (mode)
        motor = static_cast<u8>(command & 3U);
        if (!poll) analog_mode = static_cast<u8>((command >> 8U) & 0xFFU);
        return true;
    }
    if (cmd == 0x00U) return true;
    char b[80];
    std::snprintf(b, sizeof b, "SI pad: unknown direct command 0x%06X", command & 0xFFFFFFU);
    error = b;
    return false;
}

SerialInterface::SerialInterface(core::Scheduler& scheduler, ProcessorInterface& pi)
    : scheduler_(scheduler), pi_(pi) {}

void SerialInterface::update_interrupt() {
    // Dolphin UpdateInterrupts: RDSTINT follows the RDST bits
    bool rdst = false;
    for (unsigned k = 0; k < 4; ++k) rdst = rdst || (sisr_ & (si::SR_RDST << si::sisr_shift(k))) != 0U;
    if (rdst) comcsr_ |= si::RDSTINT; else comcsr_ &= ~si::RDSTINT;
    const bool tc = (comcsr_ & si::TCINT) != 0U && (comcsr_ & si::TCINTMSK) != 0U;
    const bool rd = (comcsr_ & si::RDSTINT) != 0U && (comcsr_ & si::RDSTINTMSK) != 0U;
    if (tc || rd) pi_.raise(pi::CAUSE_SI); else pi_.lower(pi::CAUSE_SI);
}

bool SerialInterface::mmio_read(u32 offset, unsigned size, u64& value) {
    if (size != 4U || (offset & 3U) != 0U) return fail("SI: only aligned 32-bit accesses are implemented");
    if (offset < 0x30U) {
        const unsigned c = offset / 0xCU, r = offset % 0xCU;
        if (r == 0U) { value = outbuf_[c]; return true; }
        value = r == 4U ? inbuf_h_[c] : inbuf_l_[c];
        if (c == 0U) {
            ++ch0_reads_;
            if (r == 4U) { ch0_last_hi_ = inbuf_h_[0]; ch0_pressed_seen_ = static_cast<u16>(ch0_pressed_seen_ | ((inbuf_h_[0] >> 16U) & 0x1F7FU)); }
        }
        sisr_ &= ~(si::SR_RDST << si::sisr_shift(c)); // data consumed (Dolphin: reading either word)
        update_interrupt();
        return true;
    }
    switch (offset) {
    case 0x30: value = sipoll_; return true;
    case 0x34: value = comcsr_; return true;
    case 0x38: value = sisr_; return true;
    case 0x3C: value = exilk_; return true;
    default: break;
    }
    if (offset >= 0x80U && offset < 0x100U) {
        value = (u64{io_[offset - 0x80U]} << 24U) | (u64{io_[offset - 0x7FU]} << 16U) | (u64{io_[offset - 0x7EU]} << 8U) | io_[offset - 0x7DU];
        return true;
    }
    return fail("SI: register not implemented");
}

bool SerialInterface::mmio_write(u32 offset, unsigned size, u64 value) {
    if (size != 4U || (offset & 3U) != 0U) return fail("SI: only aligned 32-bit accesses are implemented");
    const auto v = static_cast<u32>(value);
    if (offset < 0x30U) {
        const unsigned c = offset / 0xCU;
        // SICnINBUFH/L can also be written by software (Dolphin: plain stores); the
        // next poll result replaces them
        if (offset % 0xCU == 4U) { inbuf_h_[c] = v; return true; }
        if (offset % 0xCU == 8U) { inbuf_l_[c] = v; return true; }
        outbuf_[c] = v;
        return true;
    }
    if (offset >= 0x80U && offset < 0x100U) {
        for (unsigned i = 0; i < 4; ++i) io_[offset - 0x80U + i] = static_cast<u8>(v >> (24U - i * 8U));
        return true;
    }
    switch (offset) {
    case 0x30: sipoll_ = v; return true;
    case 0x34: {
        if ((comcsr_ & si::TSTART) != 0U && (v & si::TSTART) != 0U) return fail("SI: transfer started while one is in progress");
        const u32 keep = comcsr_ & (si::TCINT | si::COMERR | si::RDSTINT);
        comcsr_ = (v & ~(si::TCINT | si::COMERR | si::RDSTINT)) | keep;
        if ((v & si::TCINT) != 0U) comcsr_ &= ~si::TCINT; // write 1 to clear
        if ((v & si::TSTART) != 0U && !start_transfer()) { comcsr_ &= ~si::TSTART; return false; }
        update_interrupt();
        return true;
    }
    case 0x38: {
        u32 w1c = 0;
        for (unsigned c = 0; c < 4; ++c) w1c |= (si::SR_NOREP | si::SR_COLL | si::SR_OVRUN | si::SR_UNRUN) << si::sisr_shift(c);
        sisr_ &= ~(v & w1c);
        if ((v & si::SISR_WR) != 0U) {
            // Dolphin: the output words go to the devices, then WR and WRST clear
            for (unsigned c = 0; c < 4; ++c) {
                std::string error;
                if (devices_[c] && !devices_[c]->send_command(outbuf_[c], (sipoll_ & (0x80U >> c)) != 0U, error))
                    return fail(error);
            }
            for (unsigned c = 0; c < 4; ++c) sisr_ &= ~(si::SR_WRST << si::sisr_shift(c));
        }
        update_interrupt();
        return true;
    }
    case 0x3C: exilk_ = v & 0x80000000U; return true;
    default: return fail("SI: register not implemented");
    }
}

bool SerialInterface::start_transfer() {
    const unsigned channel = (comcsr_ >> 1U) & 3U;
    u32 out_len = (comcsr_ >> 16U) & 0x7FU, in_len = (comcsr_ >> 8U) & 0x7FU;
    if (out_len == 0U) out_len = 128U;
    if (in_len == 0U) in_len = 128U;
    const std::vector<u8> out(io_.begin(), io_.begin() + out_len);
    std::optional<std::vector<u8>> response;
    if (channel == 0U) {
        char c[8];
        std::snprintf(c, sizeof c, " %02X", out.empty() ? 0U : out[0]);
        ch0_commands_ += c;
        if (ch0_commands_.size() > 24U) ch0_commands_.erase(0, ch0_commands_.size() - 24U);
    }
    if (devices_[channel]) {
        std::string error;
        response = devices_[channel]->transfer(out, error);
        if (!response) return fail(error);
    }
    scheduler_.schedule_in(0, "SI transfer", [this, channel, in_len, response](u64, u64) {
        const unsigned sh = si::sisr_shift(channel);
        // Dolphin RunSIBuffer: COMERR is the result of this transfer (set only when the
        // channel gave no response, which also sets NOREP); a response of another length
        // than INLNGTH is only logged there, with no error bit
        comcsr_ &= ~si::COMERR;
        if (!response) {
            sisr_ |= si::SR_NOREP << sh;
            comcsr_ |= si::COMERR;
        } else {
            const auto n = static_cast<u32>(std::min<std::size_t>(response->size(), in_len));
            for (u32 i = 0; i < n; ++i) io_[i] = (*response)[i];
        }
        comcsr_ &= ~si::TSTART;
        comcsr_ |= si::TCINT;
        update_interrupt();
    });
    return true;
}

// Dolphin UpdateDevices: every channel; success sets RDST, no response sets
// NOREP and ERRSTAT; ERRLATCH keeps any error until the buffer is rewritten.
void SerialInterface::poll() {
    ++polls_;
    for (unsigned c = 0; c < 4; ++c) {
        const unsigned sh = si::sisr_shift(c);
        u32 errlatch = inbuf_h_[c] & 0x40000000U;
        u32 hi = 0, lo = 0;
        if (devices_[c] && devices_[c]->get_data(hi, lo)) {
            inbuf_h_[c] = hi;
            inbuf_l_[c] = lo;
            sisr_ |= si::SR_RDST << sh;
        } else {
            sisr_ |= si::SR_NOREP << sh;
            errlatch = 0x40000000U;
            inbuf_h_[c] |= 0x80000000U; // ERRSTAT
        }
        inbuf_h_[c] = (inbuf_h_[c] & ~0x40000000U) | errlatch;
    }
    update_interrupt();
}

std::string SerialInterface::activity() const {
    char b[200];
    std::snprintf(b, sizeof b, "SI: SIPOLL %08X, %llu polls, channel 0 buffer read %llu times (last high word %08X, buttons seen by the game %04X)%s%s",
                  sipoll_, static_cast<unsigned long long>(polls_), static_cast<unsigned long long>(ch0_reads_), ch0_last_hi_,
                  ch0_pressed_seen_, ch0_commands_.empty() ? "" : ", commands", ch0_commands_.c_str());
    return b;
}

} // namespace orca::hw
