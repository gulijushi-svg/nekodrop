#pragma once

// Frozen hardware abstraction contract for rtlradio (RTL8852BE / RTL8852CE).
// Only standard C++20 headers are permitted here; zero Windows or devourer headers.

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace rtlradio {

struct RtlRxFrame {
    const uint8_t *data = nullptr;
    size_t len = 0;
    uint8_t channel = 0;
    int8_t rssi_dbm = -100;
    uint64_t timestamp_us = 0;
    bool fcs_ok = true;
    bool decrypted = false;
};

struct RtlTxRate {
    uint8_t mcs = 0;
    uint8_t nss = 1;
    uint8_t bw_mhz = 20;
    bool is_he = false;
    bool is_vht = false;
    bool is_ht = false;
    bool short_gi = false;
};

struct RtlTxStats {
    uint64_t tx_packets = 0;
    uint64_t tx_ok = 0;
    uint64_t tx_failed = 0;
    uint64_t rx_packets = 0;
    uint64_t rx_fcs_error = 0;
};

enum class RtlIdentityMode : uint8_t {
    Monitor = 0,
    Awdl = 1,
    Station = 2,
};

class IRtlHw {
public:
    virtual ~IRtlHw() = default;

    using RxCallback = std::function<void(const RtlRxFrame &)>;

    virtual bool open(std::string &err) = 0;
    virtual void close() = 0;

    virtual bool is_8852b() const = 0;
    virtual std::array<uint8_t, 6> hw_mac() const = 0;

    virtual bool start_rx(RxCallback cb, std::string &err) = 0;
    virtual void stop_rx() = 0;

    virtual bool set_channel(uint8_t channel, uint8_t width_mhz) = 0;
    virtual uint8_t current_channel() const = 0;
    virtual uint8_t current_width_mhz() const = 0;

    virtual bool set_identity(RtlIdentityMode mode,
                              const std::array<uint8_t, 6> &bssid,
                              uint16_t aid) = 0;
    virtual bool clear_identity(RtlIdentityMode mode) = 0;

    virtual bool transmit_frame(const uint8_t *frame,
                                size_t len,
                                const RtlTxRate &rate,
                                bool expect_ack) = 0;
    virtual bool transmit_radiotap(const uint8_t *radiotap_frame,
                                   size_t len) = 0;

    virtual void set_tx_kick_deferred(bool deferred) = 0;
    virtual void tx_kick() = 0;

    virtual RtlTxStats tx_stats() const = 0;

    // Note: KestrelFw::fw_ba_cam() is 8852C-only; 8852B implementations must return false / no-op.
    virtual bool accept_block_ack(const std::array<uint8_t, 6> &peer,
                                  uint8_t tid,
                                  uint16_t ssn,
                                  uint16_t win_size) = 0;
    virtual void end_block_ack(const std::array<uint8_t, 6> &peer,
                               uint8_t tid) = 0;
    virtual void set_tx_ampdu(bool enabled) = 0;
};

std::unique_ptr<IRtlHw> create_devourer_hw();

} // namespace rtlradio
