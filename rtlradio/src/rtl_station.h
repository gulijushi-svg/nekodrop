// SPDX-License-Identifier: GPL-2.0-only
/* 802.11 STA on RTL8852BE / RTL8852CE concurrent radio: host-side CCMP and
 * fixed rates through IRtlHw only (rtl_hw.h). No devourer headers here. */
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "ccmp.h"
#include "rtl_hw.h"
#include "sta_device.h"

namespace rtlradio {

class RtlStation final : public StaDevice {
public:
  using Logger = std::function<void(const std::string &)>;

  RtlStation(IRtlHw &hw, Logger log) : _hw(hw), _log(std::move(log)) {}

  /* ---- StaDevice ---- */
  bool sta_join(const StaParams &p) override;
  bool sta_associated(uint16_t aid, uint8_t dtim_period) override;
  void sta_join_update(const StaParams &p) override { _params = p; }
  bool sta_set_key(bool group, unsigned key_index, const uint8_t key[16]) override;
  bool sta_set_mfp(bool on) override {
    _mfp = on;
    return true;
  }
  bool sta_set_igtk(unsigned, const uint8_t *, uint64_t) override { return true; }
  bool sta_rate_control() override { return false; }
  bool sta_tlc() const override { return false; }
  int sta_transmit(const uint8_t *frame, size_t len, const TxRate &rate, bool encrypt) override;
  bool sta_add_rx_ba(unsigned tid, uint16_t ssn, uint16_t window) override;
  bool sta_remove_rx_ba(unsigned tid) override;
  void sta_leave() override;
  const StaParams &sta_params() const override { return _params; }

  /* ---- Radio side (aligned with MtStation) ---- */
  bool joined() const { return _active; }
  uint8_t channel() const { return _params.channel; }
  uint8_t width() const { return static_cast<uint8_t>(_associated ? _params.width : 20); }
  const uint8_t *ap() const { return _params.bssid; }
  bool associated() const { return _associated; }

  void on_channel(bool here);
  bool here() const { return _here; }
  int send_null(bool sleep);
  bool null_pending() const { return _null_token >= 0; }
  unsigned inflight_count() const { return static_cast<unsigned>(_inflight.size()); }

  /* True when the frame was handled for the station path. */
  bool receive(const RtlRxFrame &in);
  bool take(RxFrame &out);
  void tick();

  bool on_tx_status(unsigned token, bool acked);

  struct Stats {
    uint64_t tx = 0, tx_acked = 0, tx_failed = 0, tx_held = 0, tx_dropped = 0;
    uint64_t rx = 0, rx_opened = 0, rx_bad_mic = 0, rx_no_key = 0, rx_replay = 0, rx_repeat = 0;
    uint64_t rx_others = 0;
    uint64_t rx_retry = 0;
    uint64_t rx_reordered = 0, rx_late = 0;
    uint64_t sleep_sent = 0, sleep_acked = 0, wake_sent = 0, wake_acked = 0;
  };
  const Stats &stats() const { return _stats; }
  std::string rate_name() const;

private:
  using Clock = std::chrono::steady_clock;
  struct Held {
    std::vector<uint8_t> frame;
    RtlTxRate rate{};
    bool data = false;
    bool expect_ack = false;
  };
  struct Rx {
    std::vector<uint8_t> frame;
    int8_t dbm = 0;
    uint8_t channel = 0;
    bool opened = false, group = false, drop = false;
    unsigned replay = 0;
    uint64_t pn = 0;
  };
  struct Reorder {
    bool on = false;
    uint16_t head = 0, window = 64;
    std::map<uint16_t, Rx> held;
    Clock::time_point since{};
  };

  static std::array<uint8_t, 6> mac_of(const uint8_t addr[6]);

  bool send_now(const std::vector<uint8_t> &f, const RtlTxRate &rate, bool data, bool expect_ack);
  void complete_tx(unsigned token, bool acked, bool data, bool null_sleep);
  void flush();
  RtlTxRate data_rate() const;
  RtlTxRate rate_from_tx(const TxRate &rate) const;
  void deliver(Rx &&r);
  void reorder(unsigned tid, uint16_t seq, Rx &&r);
  void release(Reorder &q, uint16_t upto);
  void release_ready(Reorder &q);

  IRtlHw &_hw;
  Logger _log;
  StaParams _params{};
  bool _active = false, _associated = false, _here = false, _mfp = false;
  uint16_t _aid = 0;
  ccmp::Key _ptk, _gtk[4];
  uint64_t _tx_pn = 0;
  uint64_t _rx_pn[17] = {}, _rx_group_pn[4] = {};
  uint16_t _tx_seq = 0, _qos_seq = 0;
  int32_t _last_rx_seq[2] = {-1, -1};
  std::deque<Held> _held;
  std::map<unsigned, bool> _inflight;
  unsigned _next_token = 1;
  int _null_token = -1;
  bool _null_sleep = false;
  Reorder _reorder[8];
  std::deque<Rx> _ready;
  std::vector<uint8_t> _out;
  unsigned _level = 2, _sent = 0, _failed = 0;
  Stats _stats;
};

} // namespace rtlradio