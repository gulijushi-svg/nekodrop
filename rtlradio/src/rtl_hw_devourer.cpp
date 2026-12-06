// SPDX-License-Identifier: GPL-2.0-only

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include "rtl_hw.h"
#include "rtl_hw_devourer_detail.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_MSC_VER)
#pragma warning(push, 3)
#endif
#include "AmpduMode.h"
#include "DeviceConfig.h"
#include "IRadio.h"
#include "PcieTransport.h"
#include "PreciseDelay.h"
#include "RadiotapBuilder.h"
#include "RxPacket.h"
#include "SelectedChannel.h"
#include "TxMode.h"
#include "TxStats.h"
#include "WiFiDriver.h"
#include "kestrel/ChipVariant.h"
#include "kestrel/HalKestrel.h"
#include "kestrel/MacRegAx.h"
#include "kestrel/RtlKestrelDevice.h"
#include "kestrel/TxSubChannel.h"
#include "logger.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace rtlradio {
namespace {

constexpr uint8_t kAwdlBssid[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};

uint64_t pack_mac(const uint8_t *mac) {
    uint64_t v = 0;
    for (int i = 0; i < 6; ++i) {
        v = (v << 8) | static_cast<uint64_t>(mac[i]);
    }
    return v;
}

std::array<uint8_t, 6> unpack_mac(uint64_t v) {
    std::array<uint8_t, 6> mac{};
    for (int i = 5; i >= 0; --i) {
        mac[static_cast<size_t>(i)] = static_cast<uint8_t>(v & 0xFFu);
        v >>= 8;
    }
    return mac;
}

ChannelWidth_t to_channel_width(uint8_t width_mhz) {
    switch (width_mhz) {
    case 40:
        return CHANNEL_WIDTH_40;
    case 80:
        return CHANNEL_WIDTH_80;
    case 160:
        return CHANNEL_WIDTH_160;
    default:
        return CHANNEL_WIDTH_20;
    }
}

devourer::TxMode to_devourer_tx_mode(const detail::NormalizedTxRate &r) {
    devourer::TxMode m{};
    m.bw_mhz = r.bw_mhz;
    m.sgi = r.short_gi;
    m.ldpc = r.ldpc;
    switch (r.mod) {
    case detail::Modulation::He:
        m.mode = devourer::TxMode::Mode::HE;
        m.he_mcs = r.mcs;
        m.he_nss = r.nss;
        m.he_gi_ltf = r.he_gi_ltf;
        break;
    case detail::Modulation::Vht:
        m.mode = devourer::TxMode::Mode::VHT;
        m.vht_mcs = r.mcs;
        m.vht_nss = r.nss;
        break;
    case detail::Modulation::Ht:
        m.mode = devourer::TxMode::Mode::HT;
        m.ht_mcs = r.mcs;
        break;
    case detail::Modulation::Legacy:
    default:
        m.mode = devourer::TxMode::Mode::Legacy;
        m.legacy_rate_500kbps = r.legacy_500kbps;
        break;
    }
    return m;
}

class DevourerRtlHw final : public IRtlHw {
public:
    DevourerRtlHw() = default;
    ~DevourerRtlHw() override { close(); }

    DevourerRtlHw(const DevourerRtlHw &) = delete;
    DevourerRtlHw &operator=(const DevourerRtlHw &) = delete;

    bool open(std::string &err) override {
        std::lock_guard<std::mutex> hw_lk(_hw_mu);
        if (_open.load(std::memory_order_acquire)) {
            err = "RTL hardware already open";
            return false;
        }

        auto logger = std::make_shared<Logger>();
        logger->set_level(Logger::Level::Info);

        devourer::PcieTransport::Config bus{};
        bus.tx_quick_submit = true;
        auto transport = devourer::PcieTransport::Open("win", logger, bus);
        if (!transport) {
            err = "Failed to open PCIe register proxy transport (is winawdl_regproxy bound?)";
            return false;
        }

        WiFiDriver driver(logger);
        devourer::DeviceConfig cfg{};
        // Match winawdl_radio default retry count so unicast STA/AWDL frames retry in hardware.
        cfg.tx.retry_limit = 7;

        auto radio = driver.CreateRadioPcie(transport, cfg);
        auto *kestrel = dynamic_cast<RtlKestrelDevice *>(radio.get());
        if (!radio || !kestrel) {
            std::ostringstream oss;
            oss << "Unsupported PCIe adapter (VID:DID="
                << std::hex << transport->pci_vendor_id() << ":" << transport->pci_device_id()
                << "); expected RTL8852BE or RTL8852CE";
            err = oss.str();
            radio.reset();
            transport.reset();
            return false;
        }

        const bool is_8852b_chip = (kestrel->variant() == kestrel::ChipVariant::C8852B);

        try {
            radio->InitWrite(SelectedChannel{44, 0, CHANNEL_WIDTH_20, 0});
        } catch (const std::exception &ex) {
            err = std::string("RTL Kestrel bring-up failed: ") + ex.what();
            radio->Stop();
            radio.reset();
            transport.reset();
            return false;
        }

        std::array<uint8_t, 6> mac{};
        if (!radio->GetPermanentMacAddress(mac.data()) || !detail::is_valid_unicast_mac(mac)) {
            mac = {0x02, 0x88, 0x52, static_cast<uint8_t>(is_8852b_chip ? 0xBE : 0xCE), 0x00, 0x01};
            logger->warn("rtl_hw: permanent EFUSE MAC unavailable, using fallback {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
                         mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        }

        // On 8852BE, replace devourer's kInjectSA with the adapter's real MAC on macid 0.
        // Leave 8852CE's post-InitWrite state identical to winawdl_radio.
        if (is_8852b_chip) {
            (void)kestrel->hal().add_self_sta(mac.data(), /*macid=*/0);
        }

        // Quiet periodic 100 ms firmware TX report info logs during steady-state operation.
        logger->set_level(Logger::Level::Warn);

        {
            std::lock_guard<std::mutex> t_lk(_transport_mu);
            _logger = std::move(logger);
            _transport = std::move(transport);
        }
        _radio = std::move(radio);
        _kestrel = kestrel;
        _is_8852b.store(is_8852b_chip, std::memory_order_release);
        _hw_mac = mac;

        _current_channel.store(44, std::memory_order_release);
        _current_width_mhz.store(20, std::memory_order_release);
        _current_center = 44;

        _hw_identity_armed = false;
        _active_mode = RtlIdentityMode::Monitor;
        _hw_own = {};
        _hw_bssid = {};
        _hw_peer = {};
        _hw_mac_channel = 44;
        _hw_mac_width_mhz = 20;
        _initial_channel_tuned = false;

        _awdl_slot = {};
        _sta_slot = {};
        _have_learned_awdl_own = false;
        _have_learned_sta_own = false;
        _have_learned_awdl_peer = false;
        _learned_awdl_own = {};
        _learned_sta_own = {};
        _learned_awdl_peer = {};
        _awdl_own_packed.store(0, std::memory_order_relaxed);
        _rx_awdl_peer_packed.store(0, std::memory_order_relaxed);

        _ba_active = false;
        _ba_hw_armed = false;
        _ba_peer = {};
        _ba_tid = 0;
        _ba_win = 64;
        _ba_active_atomic.store(false, std::memory_order_relaxed);
        _ba_tid_atomic.store(0, std::memory_order_relaxed);
        _ba_peer_packed.store(0, std::memory_order_relaxed);
        _ba_next_ssn.store(0, std::memory_order_relaxed);

        _tx_packets.store(0, std::memory_order_relaxed);
        _tx_submit_failed.store(0, std::memory_order_relaxed);
        _rx_packets.store(0, std::memory_order_relaxed);
        _rx_fcs_error.store(0, std::memory_order_relaxed);
        _last_tx_stats = {};
        _tsf_ext.reset();

        _open.store(true, std::memory_order_release);
        return true;
    }

    void close() override {
        // Stop RX thread before taking _hw_mu and stopping DMA so the RX callback
        // never deadlocks against hardware teardown.
        stop_rx();

        std::lock_guard<std::mutex> hw_lk(_hw_mu);
        if (!_open.load(std::memory_order_acquire) && !_radio && !_transport) {
            return;
        }

        if (_logger) {
            _logger->set_level(Logger::Level::Info);
        }

        std::shared_ptr<devourer::PcieTransport> t_copy;
        {
            std::lock_guard<std::mutex> t_lk(_transport_mu);
            t_copy = _transport;
            if (t_copy) {
                _last_tx_stats = t_copy->tx_stats();
            }
        }

        if (t_copy) {
            t_copy->set_tx_kick_deferred(false);
        }

        if (_radio) {
            _radio->ClearAmpduMode();
            if (_ba_hw_armed && _kestrel) {
                (void)_kestrel->hal().end_block_ack();
                _ba_hw_armed = false;
            }
            _ba_active = false;
            _ba_active_atomic.store(false, std::memory_order_release);
            if (_hw_identity_armed) {
                (void)_radio->ClearStationIdentity();
                if (_kestrel) {
                    (void)_kestrel->hal().clear_station_identity(_hw_mac.data());
                }
            }
            // Triggers RtlKestrelDevice::pcie_quiesce() -> HalKestrel::pcie_deinit(),
            // which executes the 8852BE BT-Coex release sequence before stopping DMA.
            _radio->Stop();
        }

        _kestrel = nullptr;
        _radio.reset();
        {
            std::lock_guard<std::mutex> t_lk(_transport_mu);
            _transport.reset();
            _logger.reset();
        }

        _hw_identity_armed = false;
        _active_mode = RtlIdentityMode::Monitor;
        _hw_own = {};
        _hw_bssid = {};
        _hw_peer = {};
        _awdl_slot = {};
        _sta_slot = {};
        _have_learned_awdl_peer = false;
        _learned_awdl_peer = {};
        _awdl_own_packed.store(0, std::memory_order_relaxed);
        _rx_awdl_peer_packed.store(0, std::memory_order_relaxed);
        _ba_active = false;
        _ba_hw_armed = false;
        _ba_active_atomic.store(false, std::memory_order_relaxed);
        _initial_channel_tuned = false;
        _open.store(false, std::memory_order_release);
    }

    bool is_8852b() const override {
        return _is_8852b.load(std::memory_order_acquire);
    }

    std::array<uint8_t, 6> hw_mac() const override {
        std::lock_guard<std::mutex> hw_lk(_hw_mu);
        return _hw_mac;
    }

    bool start_rx(RxCallback cb, std::string &err) override {
        if (!cb) {
            err = "RX callback must not be empty";
            return false;
        }
        if (!_open.load(std::memory_order_acquire) || !_radio) {
            err = "RTL hardware is not open";
            return false;
        }

        std::lock_guard<std::mutex> rx_lk(_rx_ctrl_mu);
        if (_rx_thread.joinable()) {
            err = "RX loop is already running";
            return false;
        }

        _tsf_ext.reset();
        IRadio *radio_ptr = _radio.get();
        _rx_thread = std::thread([this, radio_ptr, callback = std::move(cb)]() {
            radio_ptr->StartRxLoop([this, &callback](const Packet &packet) {
                _rx_packets.fetch_add(1, std::memory_order_relaxed);
                if (packet.RxAtrib.crc_err) {
                    _rx_fcs_error.fetch_add(1, std::memory_order_relaxed);
                }

                size_t len = packet.Data.size();
                if (packet.RxAtrib.fcs_present) {
                    if (len < 4) return;
                    len -= 4;
                }
                if (len == 0 || packet.Data.data() == nullptr) {
                    return;
                }

                if (!packet.RxAtrib.crc_err && len >= 20) {
                    const uint8_t *rx_bytes = packet.Data.data();
                    if (_ba_active_atomic.load(std::memory_order_acquire)) {
                        const uint8_t tid = _ba_tid_atomic.load(std::memory_order_relaxed);
                        const uint64_t ba_peer = _ba_peer_packed.load(std::memory_order_relaxed);
                        if (rx_bytes[0] == 0x84 &&
                            ((rx_bytes[17] >> 4) & 0x0Fu) == tid &&
                            pack_mac(rx_bytes + 10) == ba_peer) {
                            const uint16_t bar_ssn = static_cast<uint16_t>(
                                (static_cast<uint16_t>(rx_bytes[18]) |
                                 (static_cast<uint16_t>(rx_bytes[19]) << 8)) >> 4);
                            _ba_next_ssn.store(bar_ssn, std::memory_order_release);
                        } else if (len >= 26 &&
                                   rx_bytes[0] == 0x88 &&
                                   (rx_bytes[24] & 0x0Fu) == tid &&
                                   pack_mac(rx_bytes + 10) == ba_peer) {
                            const uint16_t seq = static_cast<uint16_t>(
                                (static_cast<uint16_t>(rx_bytes[22]) |
                                 (static_cast<uint16_t>(rx_bytes[23]) << 8)) >> 4);
                            const uint16_t cur = _ba_next_ssn.load(std::memory_order_relaxed);
                            if (((seq - cur) & 0x0FFFu) < 2048u) {
                                _ba_next_ssn.store(static_cast<uint16_t>((seq + 1u) & 0x0FFFu),
                                                   std::memory_order_release);
                            }
                        }
                    }
                    if (len >= 24 &&
                        std::memcmp(rx_bytes + 16, kAwdlBssid, 6) == 0 &&
                        (rx_bytes[10] & 0x01u) == 0) {
                        const uint64_t src = pack_mac(rx_bytes + 10);
                        if (src != 0 && src != _awdl_own_packed.load(std::memory_order_relaxed)) {
                            _rx_awdl_peer_packed.store(src, std::memory_order_relaxed);
                        }
                    }
                }

                uint64_t ts_us = 0;
                if (packet.RxAtrib.tsfl != 0 || _tsf_ext.has_prev()) {
                    ts_us = _tsf_ext.extend(packet.RxAtrib.tsfl);
                } else {
                    ts_us = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count());
                }

                RtlRxFrame frame{};
                frame.data = packet.Data.data();
                frame.len = len;
                frame.channel = _current_channel.load(std::memory_order_acquire);
                frame.rssi_dbm = detail::raw_rssi_to_dbm(packet.RxAtrib.rssi[0], packet.RxAtrib.rssi[1]);
                frame.timestamp_us = ts_us;
                frame.fcs_ok = !packet.RxAtrib.crc_err;
                frame.decrypted = packet.RxAtrib.bdecrypted;

                callback(frame);
            });
        });

        return true;
    }

    void stop_rx() override {
        std::thread to_join;
        {
            std::lock_guard<std::mutex> rx_lk(_rx_ctrl_mu);
            if (_radio) {
                _radio->StopRxLoop();
            }
            if (_rx_thread.joinable()) {
                to_join = std::move(_rx_thread);
            }
        }
        if (to_join.joinable()) {
            to_join.join();
        }
    }

    bool set_channel(uint8_t channel, uint8_t width_mhz) override {
        std::lock_guard<std::mutex> hw_lk(_hw_mu);
        if (!_open.load(std::memory_order_acquire) || !_radio) {
            return false;
        }

        const bool is_b = _is_8852b.load(std::memory_order_relaxed);
        const detail::ChannelPlan plan = detail::resolve_channel_plan(channel, width_mhz, is_b);
        if (!plan.valid) {
            return false;
        }

        const uint8_t prev_ch = _current_channel.load(std::memory_order_relaxed);
        const uint8_t prev_w = _current_width_mhz.load(std::memory_order_relaxed);
        if (plan.channel == prev_ch && plan.width_mhz == prev_w) {
            sync_channel_mac_locked(plan.channel, plan.center, plan.width_mhz);
            return true;
        }

        const bool same_band = (prev_ch <= 14) == (!plan.is_5g);
        const bool can_fast_retune = _initial_channel_tuned && same_band && prev_w == 20 && plan.width_mhz == 20;

        if (can_fast_retune) {
            _radio->FastRetune(plan.channel, /*cache_rf=*/true);
            if (is_b) {
                // Honor the 1.5 ms VCO synth-settle floor for fast_retune_ofld_8852b.
                devourer::precise_delay_us(1500);
            }
        } else {
            SelectedChannel sc{};
            sc.Channel = plan.channel;
            sc.ChannelOffset = plan.offset_40;
            sc.ChannelWidth = to_channel_width(plan.width_mhz);
            sc.Band = 0;
            _radio->SetMonitorChannel(sc);
            _initial_channel_tuned = true;
        }

        _current_channel.store(plan.channel, std::memory_order_release);
        _current_width_mhz.store(plan.width_mhz, std::memory_order_release);
        _current_center = plan.center;

        sync_channel_mac_locked(plan.channel, plan.center, plan.width_mhz);
        return true;
    }

    uint8_t current_channel() const override {
        return _current_channel.load(std::memory_order_acquire);
    }

    uint8_t current_width_mhz() const override {
        return _current_width_mhz.load(std::memory_order_acquire);
    }

    bool set_identity(RtlIdentityMode mode,
                      const std::array<uint8_t, 6> &bssid,
                      uint16_t aid) override {
        std::lock_guard<std::mutex> hw_lk(_hw_mu);
        if (!_open.load(std::memory_order_acquire) || !_radio) {
            return false;
        }

        if (mode == RtlIdentityMode::Monitor) {
            const bool ok = disarm_identity_locked();
            _active_mode = RtlIdentityMode::Monitor;
            return ok;
        }

        if (detail::is_zero_mac(bssid)) {
            return false;
        }

        std::array<uint8_t, 6> own = _hw_mac;
        if (mode == RtlIdentityMode::Awdl && _have_learned_awdl_own && _learned_awdl_own != bssid) {
            own = _learned_awdl_own;
        } else if (mode == RtlIdentityMode::Station && _have_learned_sta_own && _learned_sta_own != bssid) {
            own = _learned_sta_own;
        }
        if (own == bssid) {
            own = _hw_mac;
        }

        IdentitySlot &slot = (mode == RtlIdentityMode::Awdl) ? _awdl_slot : _sta_slot;
        slot.active = true;
        slot.own = own;
        slot.bssid = bssid;
        slot.aid = aid;

        return apply_identity_locked(mode, own, bssid);
    }

    bool clear_identity(RtlIdentityMode mode) override {
        std::lock_guard<std::mutex> hw_lk(_hw_mu);
        if (!_open.load(std::memory_order_acquire) || !_radio) {
            return false;
        }
        if (mode == RtlIdentityMode::Monitor) {
            return true;
        }

        IdentitySlot &cleared = (mode == RtlIdentityMode::Awdl) ? _awdl_slot : _sta_slot;
        cleared.active = false;
        if (mode == RtlIdentityMode::Awdl) {
            if (_ba_hw_armed && _kestrel) {
                (void)_kestrel->hal().end_block_ack();
                _ba_hw_armed = false;
            }
            _ba_active = false;
            _ba_active_atomic.store(false, std::memory_order_release);
        }

        if (_active_mode != mode) {
            return true;
        }

        const RtlIdentityMode other_mode =
            (mode == RtlIdentityMode::Awdl) ? RtlIdentityMode::Station : RtlIdentityMode::Awdl;
        const IdentitySlot &other = (other_mode == RtlIdentityMode::Awdl) ? _awdl_slot : _sta_slot;
        if (other.active) {
            return apply_identity_locked(other_mode, other.own, other.bssid);
        }

        const bool ok = disarm_identity_locked();
        _active_mode = RtlIdentityMode::Monitor;
        return ok;
    }

    bool transmit_frame(const uint8_t *frame,
                        size_t len,
                        const RtlTxRate &rate,
                        bool expect_ack) override {
        std::lock_guard<std::mutex> hw_lk(_hw_mu);
        if (!_open.load(std::memory_order_acquire) || !_radio || frame == nullptr || len < 10) {
            return false;
        }

        maybe_learn_own_mac_locked(RtlIdentityMode::Station, frame, len);

        const uint8_t ch = _current_channel.load(std::memory_order_relaxed);
        const uint8_t w = _current_width_mhz.load(std::memory_order_relaxed);
        const bool is_b = _is_8852b.load(std::memory_order_relaxed);
        const detail::NormalizedTxRate norm = detail::normalize_tx_rate(rate, ch, w, is_b);
        const devourer::TxMode tx_mode = to_devourer_tx_mode(norm);
        const std::vector<uint8_t> rtap = devourer::build_stream_radiotap(tx_mode, /*no_ack=*/!expect_ack);

        _tx_scratch.resize(rtap.size() + len);
        std::memcpy(_tx_scratch.data(), rtap.data(), rtap.size());
        std::memcpy(_tx_scratch.data() + rtap.size(), frame, len);

        _tx_packets.fetch_add(1, std::memory_order_relaxed);
        if (!_radio->send_packet(_tx_scratch.data(), _tx_scratch.size())) {
            _tx_submit_failed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    bool transmit_radiotap(const uint8_t *radiotap_frame, size_t len) override {
        std::lock_guard<std::mutex> hw_lk(_hw_mu);
        if (!_open.load(std::memory_order_acquire) || !_radio) {
            return false;
        }
        const uint16_t rlen = detail::radiotap_header_length(radiotap_frame, len);
        if (rlen == 0) {
            return false;
        }

        maybe_learn_own_mac_locked(RtlIdentityMode::Awdl, radiotap_frame + rlen, len - rlen);
        maybe_learn_awdl_peer_locked(radiotap_frame + rlen, len - rlen);

        _tx_packets.fetch_add(1, std::memory_order_relaxed);
        if (!_radio->send_packet(radiotap_frame, len)) {
            _tx_submit_failed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    void set_tx_kick_deferred(bool deferred) override {
        std::lock_guard<std::mutex> hw_lk(_hw_mu);
        if (_open.load(std::memory_order_acquire) && _transport) {
            _transport->set_tx_kick_deferred(deferred);
        }
    }

    void tx_kick() override {
        std::lock_guard<std::mutex> hw_lk(_hw_mu);
        if (_open.load(std::memory_order_acquire) && _transport) {
            (void)_transport->tx_kick();
        }
    }

    RtlTxStats tx_stats() const override {
        RtlTxStats out{};
        out.tx_packets = _tx_packets.load(std::memory_order_relaxed);
        out.rx_packets = _rx_packets.load(std::memory_order_relaxed);
        out.rx_fcs_error = _rx_fcs_error.load(std::memory_order_relaxed);

        std::shared_ptr<devourer::PcieTransport> t_copy;
        devourer::TxStats dev_stats{};
        {
            std::lock_guard<std::mutex> t_lk(_transport_mu);
            t_copy = _transport;
            if (!t_copy) {
                dev_stats = _last_tx_stats;
            }
        }
        if (t_copy) {
            dev_stats = t_copy->tx_stats();
        }

        const uint64_t ok = (dev_stats.reported >= dev_stats.given_up)
                                ? (dev_stats.reported - dev_stats.given_up)
                                : 0;
        out.tx_ok = ok;
        out.tx_failed = _tx_submit_failed.load(std::memory_order_relaxed) + dev_stats.given_up;
        return out;
    }

    bool accept_block_ack(const std::array<uint8_t, 6> &peer,
                          uint8_t tid,
                          uint16_t ssn,
                          uint16_t win_size) override {
        std::lock_guard<std::mutex> hw_lk(_hw_mu);
        if (!_open.load(std::memory_order_acquire) || !_radio || !_kestrel) {
            return false;
        }
        const uint16_t buf_sz = win_size ? win_size : 64u;
        const std::array<uint8_t, 6> own =
            _awdl_slot.active ? _awdl_slot.own
                              : (_have_learned_awdl_own ? _learned_awdl_own : _hw_mac);
        const std::array<uint8_t, 6> bssid =
            _awdl_slot.active ? _awdl_slot.bssid
                              : std::array<uint8_t, 6>{0x00, 0x25, 0x00, 0xff, 0x94, 0x73};
        const bool id_ok = _kestrel->hal().set_station_identity(own.data(), bssid.data(), peer.data());
        const bool ba_ok = id_ok && _kestrel->hal().set_block_ack_cam(tid, ssn, buf_sz);
        if (ba_ok) {
            _ba_active = true;
            _ba_hw_armed = true;
            _ba_peer = peer;
            _ba_tid = tid;
            _ba_win = buf_sz;
            _ba_peer_packed.store(pack_mac(peer.data()), std::memory_order_relaxed);
            _ba_tid_atomic.store(tid, std::memory_order_relaxed);
            _ba_next_ssn.store(static_cast<uint16_t>(ssn & 0x0FFFu), std::memory_order_release);
            _ba_active_atomic.store(true, std::memory_order_release);
            _learned_awdl_peer = peer;
            _have_learned_awdl_peer = true;
            _hw_identity_armed = true;
            _active_mode = RtlIdentityMode::Awdl;
            _hw_own = own;
            _hw_bssid = bssid;
            _hw_peer = peer;
        }
        return ba_ok;
    }

    void end_block_ack(const std::array<uint8_t, 6> &peer, uint8_t tid) override {
        std::lock_guard<std::mutex> hw_lk(_hw_mu);
        if (!_open.load(std::memory_order_acquire) || !_radio) {
            return;
        }
        if (_ba_active && (detail::is_zero_mac(peer) || (peer == _ba_peer && tid == _ba_tid))) {
            if (_ba_hw_armed && _kestrel) {
                (void)_kestrel->hal().end_block_ack();
                _ba_hw_armed = false;
            }
            _ba_active = false;
            _ba_active_atomic.store(false, std::memory_order_release);
        }
    }

    void set_tx_ampdu(bool enabled) override {
        std::lock_guard<std::mutex> hw_lk(_hw_mu);
        if (!_open.load(std::memory_order_acquire) || !_radio) {
            return;
        }
        if (!enabled) {
            _radio->ClearAmpduMode();
            return;
        }
        devourer::AmpduMode mode{};
        mode.enabled = true;
        mode.tid = 0;
        mode.max_num = 16;
        mode.density = 7;
        mode.no_ack = false;
        (void)_radio->SetAmpduMode(mode);
    }

private:
    void write_channel_mac_regs_locked(uint8_t primary, uint8_t center, uint8_t width_mhz) {
        if (!_transport) return;
        namespace r = kestrel::reg;

        const uint32_t rfmod_val = (width_mhz == 80 || width_mhz == 160) ? 2u
                                 : (width_mhz == 40)                     ? 1u
                                                                         : 0u;
        uint32_t rfmod = _transport->mmio_read<uint32_t>(r::R_AX_WMAC_RFMOD);
        rfmod = (rfmod & ~r::B_AX_WMAC_RFMOD_MSK) | (rfmod_val & r::B_AX_WMAC_RFMOD_MSK);
        _transport->mmio_write<uint32_t>(r::R_AX_WMAC_RFMOD, rfmod);

        _transport->mmio_write<uint32_t>(
            r::R_AX_TX_SUB_CARRIER_VALUE,
            kestrel::tx_sub_channels(primary, center, width_mhz));

        uint32_t rate_chk = _transport->mmio_read<uint32_t>(r::R_AX_TXRATE_CHK);
        rate_chk &= ~(r::B_AX_BAND_MODE | r::B_AX_CHECK_CCK_EN | r::B_AX_RTS_LIMIT_IN_OFDM6);
        if (width_mhz != 20) {
            rate_chk |= (primary <= 14)
                            ? r::B_AX_BAND_MODE
                            : (r::B_AX_CHECK_CCK_EN | r::B_AX_RTS_LIMIT_IN_OFDM6);
        }
        _transport->mmio_write<uint32_t>(r::R_AX_TXRATE_CHK, rate_chk);

        _hw_mac_channel = primary;
        _hw_mac_width_mhz = width_mhz;
    }

    void sync_channel_mac_locked(uint8_t primary, uint8_t center, uint8_t width_mhz) {
        if (_hw_identity_armed) {
            if (_hw_mac_channel != primary || _hw_mac_width_mhz != width_mhz) {
                write_channel_mac_regs_locked(primary, center, width_mhz);
            }
        } else if (_hw_mac_width_mhz != 20) {
            write_channel_mac_regs_locked(primary, primary, 20);
        }
    }

    std::array<uint8_t, 6> effective_awdl_peer_locked() {
        if (_ba_active) {
            return _ba_peer;
        }
        if (_have_learned_awdl_peer) {
            return _learned_awdl_peer;
        }
        const uint64_t rx_packed = _rx_awdl_peer_packed.load(std::memory_order_relaxed);
        if (rx_packed != 0) {
            const std::array<uint8_t, 6> rx_peer = unpack_mac(rx_packed);
            if (detail::is_valid_unicast_mac(rx_peer) &&
                (!_have_learned_awdl_own || rx_peer != _learned_awdl_own)) {
                _learned_awdl_peer = rx_peer;
                _have_learned_awdl_peer = true;
                return rx_peer;
            }
        }
        return {};
    }

    bool apply_identity_locked(RtlIdentityMode mode,
                               const std::array<uint8_t, 6> &own,
                               const std::array<uint8_t, 6> &bssid) {
        if (!_radio) return false;

        const uint8_t ch = _current_channel.load(std::memory_order_relaxed);
        const uint8_t w = _current_width_mhz.load(std::memory_order_relaxed);
        const std::array<uint8_t, 6> peer =
            (mode == RtlIdentityMode::Awdl) ? effective_awdl_peer_locked() : std::array<uint8_t, 6>{};
        const bool want_ba_hw = (mode == RtlIdentityMode::Awdl) && _ba_active;

        if (_hw_identity_armed && _active_mode == mode && _hw_own == own && _hw_bssid == bssid &&
            _hw_peer == peer && _ba_hw_armed == want_ba_hw &&
            _hw_mac_channel == ch && _hw_mac_width_mhz == w) {
            return true;
        }

        if (_ba_hw_armed && !want_ba_hw && _kestrel) {
            (void)_kestrel->hal().end_block_ack();
            _ba_hw_armed = false;
        }

        const bool use_peer_tma = (mode == RtlIdentityMode::Awdl) && !detail::is_zero_mac(peer) && _kestrel != nullptr;
        const bool ok = use_peer_tma
                            ? _kestrel->hal().set_station_identity(own.data(), bssid.data(), peer.data())
                            : _radio->SetStationIdentity(devourer::MacAddr{own}, devourer::MacAddr{bssid});
        if (!ok) {
            return false;
        }

        if (use_peer_tma && peer != _hw_peer && _logger) {
            _logger->warn("rtl_hw: AWDL ADDR_CAM peer tma={:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
                          peer[0], peer[1], peer[2], peer[3], peer[4], peer[5]);
        }

        if (want_ba_hw && !_ba_hw_armed && _kestrel) {
            if (_kestrel->hal().set_block_ack_cam(_ba_tid, _ba_next_ssn.load(std::memory_order_acquire), _ba_win)) {
                _ba_hw_armed = true;
            }
        }

        if (w == 20 && _hw_mac_width_mhz != 20) {
            write_channel_mac_regs_locked(ch, ch, 20);
        } else {
            _hw_mac_channel = ch;
            _hw_mac_width_mhz = w;
        }

        _hw_identity_armed = true;
        _active_mode = mode;
        _hw_own = own;
        _hw_bssid = bssid;
        _hw_peer = peer;
        return true;
    }

    bool disarm_identity_locked() {
        if (!_radio) return false;
        if (_ba_hw_armed && _kestrel) {
            (void)_kestrel->hal().end_block_ack();
            _ba_hw_armed = false;
        }
        _ba_active = false;
        _ba_active_atomic.store(false, std::memory_order_release);
        bool ok = true;
        if (_hw_identity_armed) {
            ok = _radio->ClearStationIdentity();
            if (_kestrel) {
                ok = _kestrel->hal().clear_station_identity(_hw_mac.data()) && ok;
            }
            _hw_identity_armed = false;
            _hw_own = {};
            _hw_bssid = {};
            _hw_peer = {};
            const uint8_t ch = _current_channel.load(std::memory_order_relaxed);
            _hw_mac_channel = ch;
            _hw_mac_width_mhz = 20;
            if (_is_8852b.load(std::memory_order_relaxed) && _kestrel) {
                (void)_kestrel->hal().add_self_sta(_hw_mac.data(), /*macid=*/0);
            }
        }
        return ok;
    }

    void maybe_learn_own_mac_locked(RtlIdentityMode hint_mode, const uint8_t *mpdu, size_t mpdu_len) {
        std::array<uint8_t, 6> ta{};
        if (!detail::extract_tx_addr2(mpdu, mpdu_len, ta)) {
            return;
        }

        if (hint_mode == RtlIdentityMode::Station) {
            _learned_sta_own = ta;
            _have_learned_sta_own = true;
        } else if (hint_mode == RtlIdentityMode::Awdl) {
            _learned_awdl_own = ta;
            _have_learned_awdl_own = true;
            _awdl_own_packed.store(pack_mac(ta.data()), std::memory_order_relaxed);
        }

        if (_active_mode == hint_mode && _hw_identity_armed && ta != _hw_own && ta != _hw_bssid) {
            IdentitySlot &slot = (hint_mode == RtlIdentityMode::Awdl) ? _awdl_slot : _sta_slot;
            if (slot.active) {
                slot.own = ta;
                (void)apply_identity_locked(hint_mode, ta, slot.bssid);
            }
        }
    }

    void maybe_learn_awdl_peer_locked(const uint8_t *mpdu, size_t mpdu_len) {
        if (mpdu == nullptr || mpdu_len < 24 ||
            std::memcmp(mpdu + 16, kAwdlBssid, 6) != 0 ||
            (mpdu[4] & 0x01u) != 0) {
            return;
        }
        std::array<uint8_t, 6> ra{};
        std::memcpy(ra.data(), mpdu + 4, 6);
        if (!detail::is_valid_unicast_mac(ra) ||
            (_have_learned_awdl_own && ra == _learned_awdl_own)) {
            return;
        }
        _learned_awdl_peer = ra;
        _have_learned_awdl_peer = true;
        if (_active_mode == RtlIdentityMode::Awdl && _hw_identity_armed &&
            _awdl_slot.active && _hw_peer != ra) {
            (void)apply_identity_locked(RtlIdentityMode::Awdl, _awdl_slot.own, _awdl_slot.bssid);
        }
    }

    mutable std::mutex _hw_mu;
    mutable std::mutex _transport_mu;
    std::mutex _rx_ctrl_mu;

    std::atomic<bool> _open{false};
    std::atomic<bool> _is_8852b{false};
    std::atomic<uint8_t> _current_channel{44};
    std::atomic<uint8_t> _current_width_mhz{20};

    Logger_t _logger;
    std::shared_ptr<devourer::PcieTransport> _transport;
    std::unique_ptr<IRadio> _radio;
    RtlKestrelDevice *_kestrel = nullptr;
    std::thread _rx_thread;

    std::array<uint8_t, 6> _hw_mac{};
    uint8_t _current_center = 44;

    bool _hw_identity_armed = false;
    bool _initial_channel_tuned = false;
    RtlIdentityMode _active_mode = RtlIdentityMode::Monitor;
    std::array<uint8_t, 6> _hw_own{};
    std::array<uint8_t, 6> _hw_bssid{};
    std::array<uint8_t, 6> _hw_peer{};
    uint8_t _hw_mac_channel = 44;
    uint8_t _hw_mac_width_mhz = 20;

    struct IdentitySlot {
        bool active = false;
        std::array<uint8_t, 6> own{};
        std::array<uint8_t, 6> bssid{};
        uint16_t aid = 0;
    };
    IdentitySlot _awdl_slot{};
    IdentitySlot _sta_slot{};

    bool _have_learned_awdl_own = false;
    bool _have_learned_sta_own = false;
    bool _have_learned_awdl_peer = false;
    std::array<uint8_t, 6> _learned_awdl_own{};
    std::array<uint8_t, 6> _learned_sta_own{};
    std::array<uint8_t, 6> _learned_awdl_peer{};
    std::atomic<uint64_t> _awdl_own_packed{0};
    std::atomic<uint64_t> _rx_awdl_peer_packed{0};

    bool _ba_active = false;
    bool _ba_hw_armed = false;
    std::array<uint8_t, 6> _ba_peer{};
    uint8_t _ba_tid = 0;
    uint16_t _ba_win = 64;
    std::atomic<bool> _ba_active_atomic{false};
    std::atomic<uint8_t> _ba_tid_atomic{0};
    std::atomic<uint64_t> _ba_peer_packed{0};
    std::atomic<uint16_t> _ba_next_ssn{0};

    std::vector<uint8_t> _tx_scratch;
    detail::MonotonicTsf32 _tsf_ext;

    std::atomic<uint64_t> _tx_packets{0};
    std::atomic<uint64_t> _tx_submit_failed{0};
    std::atomic<uint64_t> _rx_packets{0};
    std::atomic<uint64_t> _rx_fcs_error{0};
    devourer::TxStats _last_tx_stats{};
};

} // namespace

std::unique_ptr<IRtlHw> create_devourer_hw() {
    return std::make_unique<DevourerRtlHw>();
}

} // namespace rtlradio
