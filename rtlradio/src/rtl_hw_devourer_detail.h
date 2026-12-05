#pragma once

// Private, devourer-independent helpers for rtl_hw_devourer.cpp.
// Pure C++20 standard headers + frozen rtl_hw.h contract only.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

#include "rtl_hw.h"

namespace rtlradio::detail {

inline bool is_zero_mac(const std::array<uint8_t, 6> &mac) {
    return std::all_of(mac.begin(), mac.end(), [](uint8_t b) { return b == 0; });
}

inline bool is_valid_unicast_mac(const std::array<uint8_t, 6> &mac) {
    return !is_zero_mac(mac) && (mac[0] & 0x01u) == 0;
}

inline bool extract_tx_addr2(const uint8_t *mpdu, size_t len, std::array<uint8_t, 6> &out) {
    if (mpdu == nullptr || len < 24) return false;
    const uint8_t ftype = static_cast<uint8_t>(mpdu[0] & 0x0Cu);
    if (ftype != 0x00u && ftype != 0x08u) return false; // Mgmt or Data only
    for (size_t i = 0; i < 6; ++i) out[i] = mpdu[10 + i];
    return is_valid_unicast_mac(out);
}

inline uint16_t radiotap_header_length(const uint8_t *buf, size_t len) {
    if (buf == nullptr || len < 8 || buf[0] != 0) return 0;
    const uint16_t rlen = static_cast<uint16_t>(buf[2] | (static_cast<uint16_t>(buf[3]) << 8));
    if (rlen < 8 || static_cast<size_t>(rlen) >= len) return 0;
    return rlen;
}

struct ChannelPlan {
    bool valid = false;
    uint8_t channel = 0;
    uint8_t width_mhz = 20;
    uint8_t offset_40 = 0; // HAL_PRIME_CHNL_OFFSET: 0=none, 1=lower, 2=upper
    uint8_t center = 0;
    bool is_5g = false;
};

inline ChannelPlan resolve_channel_plan(uint8_t channel, uint8_t req_width_mhz, bool is_8852b) {
    ChannelPlan plan{};

    if (channel >= 1 && channel <= 14) {
        if (req_width_mhz != 0 && req_width_mhz != 20 && req_width_mhz != 40 && req_width_mhz != 80) {
            return plan;
        }
        plan.valid = true;
        plan.channel = channel;
        plan.width_mhz = 20;
        plan.offset_40 = 0;
        plan.center = channel;
        plan.is_5g = false;
        return plan;
    }

    if (channel < 36 || channel > 177) {
        return plan;
    }

    const bool in_low = (channel <= 64) && ((channel - 36) % 4 == 0);
    const bool in_mid = (channel >= 100 && channel <= 144) && ((channel - 100) % 4 == 0);
    const bool in_high = (channel >= 149) && ((channel - 149) % 4 == 0);
    if (!in_low && !in_mid && !in_high) {
        return plan;
    }

    uint8_t w = (req_width_mhz == 0) ? 20 : req_width_mhz;
    if (w != 20 && w != 40 && w != 80 && w != 160) {
        return plan;
    }
    if (is_8852b && w == 160) {
        return plan; // 8852B tops out at 80 MHz
    }

    if (channel >= 165) {
        w = 20; // Standalone 20 MHz channels (165+)
    } else if (w == 160 && !(channel <= 64 || (channel >= 100 && channel <= 128))) {
        w = 80;
    }

    plan.valid = true;
    plan.channel = channel;
    plan.width_mhz = w;
    plan.is_5g = true;

    if (w == 20) {
        plan.offset_40 = 0;
        plan.center = channel;
    } else if (w == 40) {
        const uint8_t base = in_low ? 36 : (in_mid ? 100 : 149);
        const bool upper = (((channel - base) / 4) % 2) != 0;
        plan.offset_40 = upper ? 2 : 1;
        plan.center = static_cast<uint8_t>(upper ? (channel - 2) : (channel + 2));
    } else if (w == 80) {
        plan.offset_40 = 0;
        uint8_t bs = 36;
        if (channel <= 48) bs = 36;
        else if (channel <= 64) bs = 52;
        else if (channel <= 112) bs = 100;
        else if (channel <= 128) bs = 116;
        else if (channel <= 144) bs = 132;
        else bs = 149;
        plan.center = static_cast<uint8_t>(bs + 6);
    } else {
        plan.offset_40 = 0;
        plan.center = (channel <= 64) ? 50 : 114;
    }

    return plan;
}

enum class Modulation : uint8_t {
    Legacy = 0,
    Ht = 1,
    Vht = 2,
    He = 3,
};

struct NormalizedTxRate {
    Modulation mod = Modulation::Legacy;
    uint8_t legacy_500kbps = 12; // 6 Mbps OFDM
    uint8_t mcs = 0;
    uint8_t nss = 1;
    uint8_t bw_mhz = 20;
    bool short_gi = false;
    bool ldpc = false;
    uint8_t he_gi_ltf = 2; // 2=2xLTF+1.6us, 3=2xLTF+0.8us
};

inline uint8_t map_legacy_rate_500kbps(uint8_t mbps, bool is_5g) {
    switch (mbps) {
    case 0:
        return 12; // default 6 Mbps OFDM
    case 6:
    case 9:
    case 12:
    case 18:
    case 24:
    case 36:
    case 48:
    case 54:
        return static_cast<uint8_t>(mbps * 2);
    case 1:
        return is_5g ? uint8_t{12} : uint8_t{2};
    case 2:
        return is_5g ? uint8_t{12} : uint8_t{4};
    case 5:
        return is_5g ? uint8_t{12} : uint8_t{11};
    case 11:
        return is_5g ? uint8_t{12} : uint8_t{22};
    default:
        return 12; // 6 Mbps OFDM fallback
    }
}

inline NormalizedTxRate normalize_tx_rate(const RtlTxRate &rate,
                                          uint8_t cur_channel,
                                          uint8_t cur_width_mhz,
                                          bool is_8852b) {
    NormalizedTxRate out{};
    const bool is_5g = cur_channel > 14;
    constexpr uint8_t max_nss = 2; // Both 8852B and 8852C are 2T2R
    const uint8_t max_hw_bw = is_8852b ? 80 : 160;
    const uint8_t cur_bw = cur_width_mhz ? cur_width_mhz : 20;
    const uint8_t bw_cap = std::min(cur_bw, max_hw_bw);

    uint8_t req_bw = rate.bw_mhz ? rate.bw_mhz : 20;
    if (req_bw != 20 && req_bw != 40 && req_bw != 80 && req_bw != 160) {
        req_bw = 20;
    }
    uint8_t eff_bw = is_5g ? std::min(req_bw, bw_cap) : 20;

    if (rate.is_he) {
        out.mod = Modulation::He;
        out.nss = std::clamp<uint8_t>(rate.nss ? rate.nss : 1, 1, max_nss);
        out.mcs = std::min<uint8_t>(rate.mcs, 11);
        out.bw_mhz = eff_bw;
        out.short_gi = rate.short_gi;
        out.he_gi_ltf = rate.short_gi ? 3 : 2;
        out.ldpc = (eff_bw > 20 || out.mcs >= 10);
        return out;
    }

    if (rate.is_vht) {
        out.mod = Modulation::Vht;
        out.nss = std::clamp<uint8_t>(rate.nss ? rate.nss : 1, 1, max_nss);
        uint8_t mcs = std::min<uint8_t>(rate.mcs, 9);
        if (eff_bw == 20 && mcs > 8) {
            mcs = 8; // 802.11ac: VHT MCS9 is invalid at 20 MHz for 1SS/2SS
        }
        out.mcs = mcs;
        out.bw_mhz = eff_bw;
        out.short_gi = rate.short_gi;
        out.ldpc = (mcs == 9);
        return out;
    }

    if (rate.is_ht) {
        out.mod = Modulation::Ht;
        out.mcs = std::min<uint8_t>(rate.mcs, uint8_t{15});
        out.nss = static_cast<uint8_t>((out.mcs / 8) + 1);
        // Avoid sending 40 MHz HT on an 80 MHz channel (known Kestrel ACK quirk).
        out.bw_mhz = (eff_bw >= 40 && cur_bw == 40) ? 40 : 20;
        out.short_gi = rate.short_gi;
        out.ldpc = false;
        return out;
    }

    out.mod = Modulation::Legacy;
    out.bw_mhz = 20;
    out.legacy_500kbps = map_legacy_rate_500kbps(rate.mcs, is_5g);
    return out;
}

inline int8_t raw_rssi_to_dbm(uint8_t rssi_path_a, uint8_t rssi_path_b) {
    const uint8_t raw = rssi_path_a ? rssi_path_a : rssi_path_b;
    if (raw == 0) return -100;
    return static_cast<int8_t>(std::clamp(-110 + static_cast<int>(raw), -127, 0));
}

class MonotonicTsf32 {
public:
    void reset() {
        _has_prev = false;
        _high = 0;
        _prev_low = 0;
    }

    uint64_t extend(uint32_t tsfl) {
        if (!_has_prev) {
            _has_prev = true;
            _prev_low = tsfl;
            return tsfl;
        }
        if (tsfl < _prev_low && (_prev_low - tsfl) > 0x80000000u) {
            _high += 0x100000000ULL;
        }
        _prev_low = tsfl;
        return _high | static_cast<uint64_t>(tsfl);
    }

    bool has_prev() const { return _has_prev; }

private:
    bool _has_prev = false;
    uint64_t _high = 0;
    uint32_t _prev_low = 0;
};

} // namespace rtlradio::detail
