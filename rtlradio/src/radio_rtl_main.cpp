// SPDX-License-Identifier: GPL-2.0-only
/* nekodrop-radio-rtl: owns a Realtek RTL8852BE / RTL8852CE through the frozen
 * IRtlHw contract (rtl_hw.h, implemented over devourer by rtl_hw_devourer.cpp)
 * and relays frames for one client (awdld) over winawdl's radio pipe
 * (radio_link.h), like the other nekodrop radios.
 *
 * Usage: nekodrop-radio-rtl <channel> [--width 20|40|80] [--country CC]
 *        [--sta-config FILE] [--capture file.pcap] [--no-block-ack]
 *        [--retries 0..62] [--data-rate auto|client|MCS7/20]
 *        [--no-aggregate] [--no-quick-submit] [--run-for SECONDS]
 *
 * With --sta-config the radio also runs a Wi-Fi station (Concurrent mode):
 * iwxradio's WifiStation through RtlStation (rtl_station.h).  The card has
 * one channel at a time, so the daemon moves between AWDL's channel (6, 44 or
 * 149) and the 5 GHz access point in step with AWDL's 16-entry channel
 * sequence.  Before leaving the AP it tells it that we sleep (Null + PM) and
 * holds new frames; on return it wakes it and kicks the queued frames.
 *
 * The first version supports only a 5 GHz station: a 2.4 GHz network is
 * refused with an explicit warning, never silently joined or dropped. */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <timeapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "awdl_policy.h"
#include "block_ack.h"
#include "coex_plan.h"
#include "frame_capture.h"
#include "outgoing_session.h"
#include "pipe_server.h"
#include "radio_link.h"
#include "reorder_buffer.h"
#include "rtl_hw.h"
#include "rtl_station.h"
#include "wifi_sta.h"

using namespace rtlradio;

namespace {

using Clock = std::chrono::steady_clock;
using Mac = std::array<uint8_t, 6>;

std::atomic<bool> g_stop{false};
std::atomic<bool> g_card_dead{false};
std::atomic<bool> g_panel_open{false};

bool stopping() { return g_stop.load(); }

BOOL WINAPI on_console(DWORD) {
  g_stop = true;
  return TRUE;
}

void say(const char *format, ...) {
  static const auto start = Clock::now();
  const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
  char line[700];
  va_list args;
  va_start(args, format);
  std::vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  std::printf("[+%07.3fs] radio: %s\n", seconds, line);
  std::fflush(stdout);
}

std::string mac_str(const uint8_t *m) {
  char s[18];
  std::snprintf(s, sizeof(s), "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
  return s;
}

uint64_t now_us() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
}

/* ---- CLI ---- */

struct Options {
  uint8_t channel = 0;
  uint8_t width = 0;
  std::string country = "ZZ";
  std::string sta_config;
  std::string capture_path;
  bool block_ack = true;
  bool aggregate = true;
  bool quick_submit = true;
  bool station_24ghz = false;
  int retries = 7;
  std::string data_rate = "auto";
  unsigned run_for = 0;
  unsigned test_rx = 0, test_tx = 0, test_switch = 0, test_sta = 0;
};

std::optional<Options> parse_options(int argc, char **argv) {
  if (argc < 2) return std::nullopt;
  Options o;
  const int channel = std::atoi(argv[1]);
  if (channel < 1 || channel > 177) return std::nullopt;
  o.channel = static_cast<uint8_t>(channel);
  for (int i = 2; i < argc; ++i) {
    const std::string a = argv[i];
    const bool more = i + 1 < argc;
    if (a == "--width" && more) o.width = static_cast<uint8_t>(std::atoi(argv[++i]));
    else if (a == "--country" && more) o.country = argv[++i];
    else if (a == "--sta-config" && more) o.sta_config = argv[++i];
    else if (a == "--capture" && more) o.capture_path = argv[++i];
    else if (a == "--no-block-ack") o.block_ack = false;
    else if (a == "--no-aggregate") o.aggregate = false;
    else if (a == "--no-quick-submit") o.quick_submit = false;
    else if (a == "--aggregate") o.aggregate = true;
    else if (a == "--retries" && more) o.retries = std::atoi(argv[++i]);
    else if (a == "--data-rate" && more) o.data_rate = argv[++i];
    else if (a == "--run-for" && more) o.run_for = static_cast<unsigned>(std::atoi(argv[++i]));
    else if (a == "--test-rx" && more) o.test_rx = static_cast<unsigned>(std::atoi(argv[++i]));
    else if (a == "--test-tx" && more) o.test_tx = static_cast<unsigned>(std::atoi(argv[++i]));
    else if (a == "--test-switch" && more) o.test_switch = static_cast<unsigned>(std::atoi(argv[++i]));
    else if (a == "--test-sta" && more) o.test_sta = static_cast<unsigned>(std::atoi(argv[++i]));
    else if (a == "--station-24ghz" || a == "--sta-24ghz" || a == "--station-on-24ghz")
      o.station_24ghz = true;
    /* Accepted for command-line compatibility with the service's generic
     * options; this radio has no use for them. */
    else if ((a == "--tx-window" || a == "--bt-coex" || a == "--family" ||
              a == "--ipc") && more) { ++i; }
    else if (a == "--he80" || a == "--fast-unlock" || a == "--coex-plan" ||
             a == "--kernel" || a == "--mt7925") { }
    else return std::nullopt;
  }
  const bool wide_fits = o.channel > 14;
  if (o.width == 0) o.width = wide_fits ? 80 : 20;
  if (o.width != 20 && o.width != 40 && o.width != 80) return std::nullopt;
  if (o.width != 20 && !wide_fits) return std::nullopt;
  if (o.retries < 0 || o.retries > 62) return std::nullopt;
  if (o.country.size() != 2) return std::nullopt;
  return o;
}

/* ---- 802.11 helpers ---- */

constexpr uint8_t kAwdlBssid[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};
constexpr uint16_t kStaEthernet = 0x100;   /* a frame from the TAP adapter */
constexpr uint16_t kScanRequest = 0x101;   /* "scan [SSID hex]" on stdin */
constexpr uint16_t kRejoinRequest = 0x102; /* "rejoin" on stdin */

/* While AirDrop moves no data, Wi-Fi gets 12 of the 16 entries: AWDL keeps
 * the first four (a quarter second in every second) to be found. */
constexpr uint8_t kNoPeerAway[16] = {0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
/* Complementary 8+8 blind-discovery masks when no peer is synced yet (or
 * before awdld's counter is in step with the peer): swapping every 2 s covers
 * all 16 slots so no sparse peer schedule can stay locked in the off-channel gap. */
constexpr uint8_t kBlindScanAway[2][16] = {
    {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1},
    {1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0},
};

uint16_t fc_of(const uint8_t *f) { return static_cast<uint16_t>(f[0] | f[1] << 8); }
bool is_data(uint16_t fc) { return ((fc >> 2) & 3) == 2; }
bool is_action(uint16_t fc) { return (fc & 0xfc) == 0xd0; }
bool is_beacon(uint16_t fc) { return (fc & 0xfc) == 0x80; }

/* AWDL action frames: category 127 (vendor), Apple OUI 00:17:f2, type 8. */
bool is_awdl(const uint8_t *f, size_t len) {
  return len >= 30 && is_action(fc_of(f)) && f[24] == 127 && f[25] == 0x00 && f[26] == 0x17 &&
         f[27] == 0xf2 && f[28] == 0x08;
}

/* The AW counter and period in an AWDL action frame's sync TLV (4). */
bool frame_sync(const uint8_t *f, size_t len, unsigned &counter, unsigned &period_tu) {
  for (size_t i = 40; i + 3 <= len;) {
    const size_t n = size_t(f[i + 1]) | size_t(f[i + 2]) << 8;
    if (i + 3 + n > len) return false;
    const uint8_t *v = f + i + 3;
    if (f[i] == 4 && n >= 31) {
      period_tu = static_cast<unsigned>(v[5] | v[6] << 8);
      counter = static_cast<unsigned>(v[29] | v[30] << 8);
      return true;
    }
    i += 3 + n;
  }
  return false;
}

/* Our AWDL schedule's clock, from the sync TLV of the frames awdld sends:
 * entry k of the 16-entry channel sequence spans AWs 4k..4k+3. */
struct AwClock {
  bool valid = false;
  double aw_us = 16 * 1024.0;
  double base_us = 0;
  uint64_t last_note_us = 0;

  void note(uint64_t t_us, unsigned counter, unsigned period_tu) {
    if (period_tu < 8 || period_tu > 64) return;
    aw_us = period_tu * 1024.0;
    const double candidate = static_cast<double>(t_us) - counter * aw_us;
    if (!valid || candidate < base_us || candidate - base_us > 1.5 * aw_us ||
        t_us - last_note_us > 5000000)
      base_us = candidate;
    valid = true;
    last_note_us = t_us;
  }
  unsigned entry(uint64_t t_us) const {
    const double aws = (static_cast<double>(t_us) - (valid ? base_us : 0.0)) / aw_us;
    const int64_t aw = static_cast<int64_t>(aws >= 0 ? aws : aws - 1);
    return static_cast<unsigned>(((aw / 4) % 16 + 16) % 16);
  }
};

struct BssSeen {
  std::string ssid;
  uint8_t channel = 0;
  int8_t dbm = -127;
  std::string security;
  Clock::time_point seen{};
};

std::string bss_security(const uint8_t *ies, size_t len, uint16_t capability) {
  bool psk = false, sae = false, dot1x = false, rsn = false, owe = false;
  for (size_t i = 0; i + 2 <= len;) {
    const uint8_t id = ies[i], n = ies[i + 1];
    if (i + 2 + n > len) break;
    if (id == 48 && n >= 8) {
      rsn = true;
      const uint8_t *r = ies + i + 2;
      size_t o = 2 + 4;
      const unsigned pc = r[o] | r[o + 1] << 8;
      o += 2 + 4u * pc;
      if (o + 2 <= n) {
        const unsigned ac = r[o] | r[o + 1] << 8;
        o += 2;
        for (unsigned k = 0; k < ac && o + 4 <= n; k++, o += 4) {
          if (r[o] != 0x00 || r[o + 1] != 0x0f || r[o + 2] != 0xac) continue;
          if (r[o + 3] == 2 || r[o + 3] == 6) psk = true;
          else if (r[o + 3] == 8) sae = true;
          else if (r[o + 3] == 18) owe = true;
          else if (r[o + 3] == 1 || r[o + 3] == 5) dot1x = true;
        }
      }
    }
    i += 2 + n;
  }
  if (rsn) {
    if (psk && sae) return "wpa2/3-psk";
    if (sae) return "wpa3-sae";
    if (psk) return "wpa2-psk";
    if (owe) return "owe";
    if (dot1x) return "802.1x";
    return "rsn";
  }
  return (capability & 0x10) ? "wep" : "open";
}

/* Radiotap with a rate field only. `rate500` is the legacy rate in 500 kb/s
 * units (12 = 6 Mbit/s, 24 = 12 Mbit/s). */
std::vector<uint8_t> rate_radiotap(uint8_t rate500) {
  std::vector<uint8_t> rt(9, 0);
  rt[2] = 9;
  rt[4] = 0x04; /* present: RATE */
  rt[8] = rate500;
  return rt;
}

std::vector<uint8_t> decline_addba_response(const block_ack::Request &req,
                                            const Mac &own,
                                            const Mac &bssid) {
  std::vector<uint8_t> msg = rate_radiotap(24);
  const size_t hdr = msg.size();
  msg.resize(hdr + 24, 0);
  msg[hdr] = 0xD0;
  std::memcpy(&msg[hdr + 4], req.peer.data(), 6);
  std::memcpy(&msg[hdr + 10], own.data(), 6);
  std::memcpy(&msg[hdr + 16], bssid.data(), 6);
  const uint16_t params = static_cast<uint16_t>((1u << 1) | ((req.tid & 0x0Fu) << 2));
  const uint8_t body[] = {
      3, 1, req.dialog_token,
      37, 0, /* status 37: request declined */
      static_cast<uint8_t>(params), static_cast<uint8_t>(params >> 8),
      0, 0};
  msg.insert(msg.end(), std::begin(body), std::end(body));
  return msg;
}

/* ---- The relay ---- */

struct ClientMsg {
  uint16_t type = 0;
  std::vector<uint8_t> payload;
  Clock::time_point at = Clock::now();
};

struct RxItem {
  std::vector<uint8_t> data;
  uint8_t channel = 0;
  int8_t dbm = -100;
  uint64_t timestamp_us = 0;
  bool fcs_ok = true;
  bool decrypted = false;
};

/* The receive side of a block-ack agreement: puts the frames of the session
 * back in order before they go to awdld.  Same ReorderBuffer as winawdl. */
class SessionReorder {
public:
  void start(const Mac &peer, uint8_t tid, uint16_t first_sequence, PipeServer &pipe) {
    _peer = peer;
    _tid = tid;
    _active = true;
    _buffer.start(first_sequence, _out);
    send(pipe);
  }
  void stop(PipeServer &pipe) {
    _buffer.stop(_out);
    send(pipe);
    _active = false;
  }
  void expire(PipeServer &pipe) {
    if (!_active) return;
    _buffer.expire(ReorderBuffer::Clock::now(), _out);
    send(pipe);
  }
  bool active() const { return _active; }
  uint8_t tid() const { return _tid; }
  const Mac &peer() const { return _peer; }

  /* Takes a QoS data frame of the session if it belongs to it. */
  bool take(const uint8_t *frame, size_t len, const std::vector<uint8_t> &message, PipeServer &pipe) {
    if (!_active || len < 26 || frame[0] != 0x88 || !from_peer(frame) ||
        (frame[24] & 0x0F) != _tid)
      return false;
    _buffer.push(sequence_at(frame, 22), message, ReorderBuffer::Clock::now(), _out);
    send(pipe);
    return true;
  }

  /* A block-ack request from the session's sender moves its window. */
  void window_moved(const uint8_t *frame, size_t len, PipeServer &pipe) {
    if (!_active || len < 20 || frame[0] != 0x84 || !from_peer(frame) ||
        (frame[17] >> 4) != _tid)
      return;
    _buffer.advance_to(sequence_at(frame, 18), _out);
    send(pipe);
  }

private:
  bool from_peer(const uint8_t *frame) const {
    return std::memcmp(frame + 10, _peer.data(), _peer.size()) == 0;
  }
  static uint16_t sequence_at(const uint8_t *frame, size_t offset) {
    return static_cast<uint16_t>((frame[offset] | frame[offset + 1] << 8) >> 4);
  }
  void send(PipeServer &pipe) {
    for (const auto &message : _out)
      pipe.queue_send(RADIO_LINK_RX, std::span<const uint8_t>(message.data(), message.size()));
    _out.clear();
  }

  ReorderBuffer _buffer;
  std::vector<ReorderBuffer::Message> _out;
  Mac _peer{};
  uint8_t _tid = 0;
  bool _active = false;
};

class Relay {
public:
  Relay(IRtlHw &hw, PipeServer &pipe, const Options &options)
      : _hw(hw), _pipe(pipe), _opt(options) {
    if (!_opt.capture_path.empty()) {
      _capture = std::make_unique<FrameCapture>(_opt.capture_path);
      if (!_capture->is_open()) say("cannot write the capture file %s", _opt.capture_path.c_str());
    }
  }

  void push(ClientMsg message) {
    std::lock_guard<std::mutex> lock(_mutex);
    if (_inbox.size() < 4096) _inbox.push_back(std::move(message));
    else ++_inbox_dropped;
  }

  void client_gone() {
    std::lock_guard<std::mutex> lock(_mutex);
    _inbox.clear();
    _client_gen++;
  }

  /* Starts the Wi-Fi station beside AWDL (Concurrent mode). */
  bool start_station(StaConfig cfg) {
    if (_opt.station_24ghz) {
      say("station: StationOn24GHz is not supported on the RTL8852BE concurrent radio; "
          "only a 5 GHz Wi-Fi network can share the card with AirDrop");
      say("event: wifi failed");
      return false;
    }
    if (cfg.channel <= 14) {
      say("station: \"%s\" is on 2.4 GHz (channel %u); the RTL8852BE joins only 5 GHz "
          "networks beside AirDrop",
          cfg.ssid.c_str(), cfg.channel);
      say("event: wifi failed");
      return false;
    }
    if (cfg.max_width > 80) cfg.max_width = 80;
    /* 8852B has no RX BA CAM (design 4.2): the station must stay single-MPDU
     * from the AP's side even if the service's sta.conf asked otherwise. */
    if (_hw.is_8852b()) cfg.block_ack = false;
    _sta_bssid = Mac{};
    std::memcpy(_sta_bssid.data(), cfg.bssid, 6);
    const auto log = [](const std::string &line) { say("%s", line.c_str()); };
    _sta_dev = std::make_unique<RtlStation>(_hw, log);
    _sta = std::make_unique<WifiStation>(*_sta_dev, log);
    std::string error;
    if (!_sta->start(cfg, error)) {
      say("station: %s", error.c_str());
      say("event: wifi failed");
      _sta.reset();
      _sta_dev.reset();
      return false;
    }
    if (_sta_dev->ap()) std::memcpy(_sta_bssid.data(), _sta_dev->ap(), 6);
    say("station: joining \"%s\" on channel %u, AWDL on %u%s", cfg.ssid.c_str(), cfg.channel, channel,
        cfg.channel == channel ? " (one channel for both)" : " (the card moves between the two)");
    return true;
  }

  WifiStation *station() { return _sta.get(); }

  void run() {
    std::string error;
    if (!_hw.start_rx([this](const RtlRxFrame &frame) { on_rx(frame); }, error)) {
      say("bring-up failed: %s", error.c_str());
      g_card_dead = true;
      g_stop = true;
      return;
    }
    auto last_report = Clock::now();
    unsigned idle = 0;
    while (!g_stop) {
      bool did = drain_inbox();
      did |= drain_rx();
      did |= schedule() > 0;
      if (on_awdl_air()) {
        did |= send_pending_ctrl();
        did |= send_pending_mcast();
        did |= send_pending_retries();
        did |= send_pending_data();
      } else {
        prune_stale_ctrl();
      }
      if (_sta) did |= station_tick() > 0;
      if (_rx_reorder.active()) _rx_reorder.expire(_pipe);
      _pipe.flush_send();
      if (did) {
        idle = 0;
        SwitchToThread();
      } else if (_ps_asked) {
        SwitchToThread();
      } else if (g_panel_open.load(std::memory_order_relaxed)) {
        Sleep(1);
      } else if (++idle > 4) {
        Sleep(1);
      } else {
        SwitchToThread();
      }
      if (Clock::now() - last_report > std::chrono::seconds(10)) {
        report();
        last_report = Clock::now();
      }
    }
    _hw.stop_rx();
  }

  void report() {
    const RtlTxStats s = _hw.tx_stats();
    if (s.tx_failed >= _last_hw_tx_failed) {
      const uint64_t df = s.tx_failed - _last_hw_tx_failed;
      if (_sta_dev && station_on_air() && _hw.current_channel() == _sta_dev->channel()) {
        _wifi_tx_failed += df;
      } else {
        _awdl_tx_failed += df;
      }
      _last_hw_tx_failed = s.tx_failed;
    }
    say("rx: %llu frames, %llu AWDL, %llu addressed to us (%llu%% repeats); tx: %llu sent, "
        "%llu acked, %llu failed, %llu refused; channel %u, %u MHz; moved %llu times",
        _rx, _rx_awdl, _rx_to_us, _rx_to_us ? _rx_to_us_retry * 100 / _rx_to_us : 0ull,
        s.tx_packets, s.tx_ok, s.tx_failed, _tx_refused, _hw.current_channel(),
        _hw.current_width_mhz(), _moves);
    say("awdl: group_rx=%llu fcs_err=%llu awdl_ch_rx=%llu tx_unicast=%llu tx_mcast=%llu stale=%llu win_hold=%llu "
        "mcast_hold=%llu hs_retry=%llu addba_declined=%llu awdl_fail=%llu wifi_fail=%llu sync=%u",
        _rx_group_data, s.rx_fcs_error, _rx_on_awdl_ch, _tx_unicast, _tx_mcast, _tx_stale, _window_holds, _mcast_holds,
        _tx_handshake_retry, _addba_declined, _awdl_tx_failed, _wifi_tx_failed, _awdld_in_step ? 1u : 0u);
    if (_sta) {
      const RtlStation::Stats &st = _sta_dev->stats();
      say("wifi: %s, %llu packets in, %llu out; frames %llu sent, %llu acked, %llu failed; "
          "rx_retry=%llu/%llu; sleep/wake %llu/%llu and %llu/%llu acked; channel moves %llu (%llu us average)",
          _sta->state_name(), _sta->rx_packets(), _sta->tx_packets(), st.tx, st.tx_acked,
          st.tx_failed, st.rx_retry, st.rx, st.sleep_sent, st.sleep_acked, st.wake_sent, st.wake_acked, _moves,
          _moves ? _move_us / _moves : 0ull);
    }
  }

  uint8_t channel = 0;
  uint8_t width = 20;

private:
  /* ---- Receive path ---- */

  void on_rx(const RtlRxFrame &f) {
    if (!f.data || !f.len) return;
    RxItem item;
    item.data.assign(f.data, f.data + f.len);
    item.channel = f.channel;
    item.dbm = f.rssi_dbm;
    item.timestamp_us = f.timestamp_us;
    item.fcs_ok = f.fcs_ok;
    item.decrypted = f.decrypted;
    std::lock_guard<std::mutex> lock(_mutex);
    if (_rx_queue.size() < 8192) _rx_queue.push_back(std::move(item));
    else ++_rx_dropped;
  }

  bool drain_rx() {
    bool did = false;
    for (;;) {
      RxItem item;
      {
        std::lock_guard<std::mutex> lock(_mutex);
        if (_rx_queue.empty()) break;
        item = std::move(_rx_queue.front());
        _rx_queue.pop_front();
      }
      handle_rx(item);
      did = true;
    }
    return did;
  }

  void handle_rx(const RxItem &item) {
    const uint8_t *f = item.data.data();
    const size_t len = item.data.size();
    if (_capture) {
      FrameCapture::RxInfo info{};
      info.bandwidth = _hw.current_width_mhz() == 80 ? 2 : (_hw.current_width_mhz() == 40 ? 1 : 0);
      info.dbm = item.dbm;
      info.bad_fcs = !item.fcs_ok;
      _capture->received(std::span<const uint8_t>(f, len), info);
    }
    if (!item.fcs_ok) return;
    ++_rx;
    if (item.channel == channel) ++_rx_on_awdl_ch;
    if (len < 10) return;
    if (_own_set && len >= 16 && std::memcmp(f + 10, _own.data(), 6) == 0) return;

    note_bss(item);

    /* Route station BSS frames via WifiStation::owns() (handles FromDS addr2 == BSSID
     * for downlink data frames as well as management/beacon frames) plus BAR frames. */
    if (station_on_air() && len >= 20) {
      const RxFrame r{f, len, item.dbm, item.channel, 0, 0, false};
      const bool bar = (f[0] & 0xfc) == 0x84 && std::memcmp(f + 10, _sta_dev->ap(), 6) == 0;
      if (bar || _sta->owns(r)) {
        RtlRxFrame station_frame{f, len, item.channel, item.dbm, item.timestamp_us,
                                 item.fcs_ok, item.decrypted};
        if (_sta_dev->receive(station_frame)) {
          RxFrame out{};
          while (_sta_dev->take(out)) _sta->on_frame(out);
        }
        return;
      }
    }
    if (station_only()) return;

    /* A block-ack request (20 bytes) moves the receive window of an open AWDL session. */
    if (_rx_reorder.active() && len >= 20 && f[0] == 0x84) {
      _rx_reorder.window_moved(f, len, _pipe);
      return;
    }
    if (len < 24) return;

    if (is_awdl(f, len)) {
      ++_rx_awdl;
      uint8_t seq[16];
      if (awdl::peer_sequence(f, len, seq) && std::memcmp(seq, _peer_seq, 16) != 0) {
        std::memcpy(_peer_seq, seq, 16);
        if (_peer_seq_logged < 20) {
          ++_peer_seq_logged;
          std::string sstr;
          for (unsigned n = 0; n < 16; ++n) {
            sstr += (n ? " " : "") + std::to_string(unsigned(seq[n]));
          }
          say("peer sequence %s", sstr.c_str());
        }
        const unsigned ch = awdl::peer_channel(seq);
        if (ch && ch != _peer5g) {
          _peer5g = ch;
          say("event: peer-channel %u", ch);
        }
      }
      char country[3];
      if (awdl::peer_country(f, len, country) && _peer_country.note(country))
        say("event: peer-country %s", _peer_country.confirmed);
      if (item.channel == channel) {
        const auto now = Clock::now();
        _master_sync.parse_tlv4(f, len, now);
        Mac src{};
        std::memcpy(src.data(), f + 10, 6);
        if (_peer_windows.size() < 32 || _peer_windows.count(src)) {
          auto &sched = _peer_windows[src];
          sched.note_frame(f, len, now);
          sched.inherit_sync(_master_sync);
        }
      }
    }

    if (is_data(fc_of(f)) && (f[4] & 1) && std::memcmp(f + 16, kAwdlBssid, 6) == 0) {
      ++_rx_group_data;
    }

    const bool to_us = _own_set && std::memcmp(f + 4, _own.data(), 6) == 0;
    if (to_us && is_data(fc_of(f))) {
      ++_rx_to_us;
      if (f[1] & 0x08) ++_rx_to_us_retry;
      _last_awdl_data_us = now_us();
      if (std::memcmp(f + 16, kAwdlBssid, 6) == 0) {
        const bool pm = (f[1] & 0x10) != 0;
        Mac src{};
        std::memcpy(src.data(), f + 10, 6);
        if (auto it = _peer_windows.find(src); it != _peer_windows.end()) {
          it->second.note_data_rx(Clock::now(), pm);
        }
        _tcp_acks.note_peer_rx(f, len);
        _handshake_retries.erase(src);
        if (!trace_awdl_tcp("RX", f, len) && _non_tcp_rx_logged < 10) {
          ++_non_tcp_rx_logged;
          const uint16_t fc = fc_of(f);
          size_t hdr = (fc & 0x80u) ? ((fc & 0x8000u) ? 30u : 26u) : 24u;
          size_t skip = 0, wrapped_len = 0, end = len;
          if (hdr < len && awdl::unwrap_rfc1042_awdl(f + hdr, len - hdr, skip, wrapped_len)) {
            hdr += skip;
            end = hdr + wrapped_len;
          }
          uint16_t eth = 0;
          uint8_t proto = 0;
          if (end >= hdr + 16u) {
            eth = static_cast<uint16_t>((static_cast<uint16_t>(f[hdr + 14]) << 8) | f[hdr + 15]);
            if (eth == 0x86DDU && end >= hdr + 56u) {
              proto = f[hdr + 16 + 6];
            }
          }
          say("awdl-rx non-tcp fc=%02x%02x len=%zu retry=%u eth=%04x proto=%u", f[0], f[1], len,
              (f[1] & 0x08) ? 1u : 0u, eth, proto);
        }
      }
    }

    /* Block Ack action frames from an AWDL peer: the card keeps the session,
     * the daemon answers the handshake. */
    if (to_us && is_action(fc_of(f)) && len >= 24 + 3 && f[24] == 3) {
      if (std::memcmp(f + 16, kAwdlBssid, 6) == 0) {
        Mac src{};
        std::memcpy(src.data(), f + 10, 6);
        _peer_windows[src].note_data_rx(Clock::now(), (f[1] & 0x10) != 0);
      }
      block_ack_action(item);
      return;
    }

    if (_bssid_set && std::memcmp(f + 16, _bssid.data(), 6) != 0) return;
    std::vector<uint8_t> outgoing = make_rx_message(f, len, item.dbm);
    if (_rx_reorder.active() && _rx_reorder.take(f, len, outgoing, _pipe)) return;
    _pipe.queue_send(RADIO_LINK_RX, std::span<const uint8_t>(outgoing.data(), outgoing.size()));
  }

  std::vector<uint8_t> make_rx_message(const uint8_t *f, size_t len, int8_t dbm) {
    std::vector<uint8_t> message(10, 0);
    message[2] = 10;
    const uint32_t present = (1u << 1) | (1u << 5);
    std::memcpy(&message[4], &present, 4);
    message[8] = 0;
    message[9] = static_cast<uint8_t>(static_cast<int8_t>(dbm));
    message.insert(message.end(), f, f + len);
    return message;
  }

  void note_bss(const RxItem &item) {
    const uint8_t *f = item.data.data();
    const size_t len = item.data.size();
    if (len < 36) return;
    const uint16_t fc = fc_of(f);
    const bool beacon = (fc & 0xfc) == 0x80 || (fc & 0xfc) == 0x50;
    if (_scan.active) {
      ++_scan.frames;
      _scan.beacons += beacon;
      auto &h = _scan.heard[item.channel];
      ++h.first;
      h.second += beacon;
    }
    if (!beacon) return;
    const std::string key = mac_str(f + 16);
    if (_bss.size() >= 256 && !_bss.count(key)) return;
    BssSeen &b = _bss[key];
    const uint8_t *ies = f + 36;
    const size_t n = len - 36;
    uint8_t ch = item.channel;
    for (size_t i = 0; i + 2 <= n;) {
      const uint8_t id = ies[i], l = ies[i + 1];
      if (i + 2 + l > n) break;
      if (id == 0 && l <= 32) b.ssid.assign(reinterpret_cast<const char *>(ies + i + 2), l);
      else if ((id == 3 || id == 61) && l >= 1 && ies[i + 2]) ch = ies[i + 2];
      i += 2 + l;
    }
    b.channel = ch;
    b.dbm = item.dbm;
    b.security = bss_security(ies, n, static_cast<uint16_t>(f[34] | f[35] << 8));
    b.seen = Clock::now();
  }

  /* ---- Sending path ---- */

  bool on_awdl_air() const {
    if (_scan.active) return false;
    if (station_only()) return false;
    return _hw.current_channel() == channel;
  }

  bool station_only() const { return _sta && !_pipe.connected(); }

  bool drain_inbox() {
    bool did = false;
    std::deque<ClientMsg> local;
    uint64_t gen = 0;
    {
      std::lock_guard<std::mutex> lock(_mutex);
      gen = _client_gen;
      while (!_inbox.empty()) {
        local.push_back(std::move(_inbox.front()));
        _inbox.pop_front();
      }
    }
    if (_seen_client_gen != gen) {
      _seen_client_gen = gen;
      _pending_ctrl.clear();
      _pending_mcast.clear();
      _pending_data.clear();
      _handshake_retries.clear();
      _peer_windows.clear();
      _master_sync = {};
      _awdld_in_step = false;
      _tcp_acks.clear();
      _hold_since = {};
      _hold_off_until = {};
      _mcast_hold_since = {};
      _mcast_hold_off_until = {};
      _outgoing.close();
      if (_rx_reorder.active()) _rx_reorder.stop(_pipe);
      _hw.end_block_ack(Mac{}, 0);
      _hw.set_tx_ampdu(false);
    }
    while (!local.empty()) {
      ClientMsg message = std::move(local.front());
      local.pop_front();
      handle(message);
      did = true;
    }
    std::vector<uint8_t> shm_payload;
    while (_pending_data.size() < 4096 && _pipe.pop_shm_tx(shm_payload)) {
      enqueue_tx(ClientMsg{RADIO_LINK_TX, std::move(shm_payload), Clock::now()});
      shm_payload.clear();
      did = true;
    }
    return did;
  }

  void enqueue_tx(ClientMsg &&message) {
    const auto &payload = message.payload;
    if (payload.size() < 4) return;
    const size_t rt = payload[2] | static_cast<size_t>(payload[3]) << 8;
    if (rt >= payload.size() || payload.size() - rt < 10) return;
    const uint8_t *f = payload.data() + rt;
    const size_t len = payload.size() - rt;

    if (is_awdl(f, len)) {
      unsigned counter = 0, period = 0;
      if (frame_sync(f, len, counter, period)) {
        const uint64_t at = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(message.at.time_since_epoch()).count());
        _aw.note(at, counter, period);
        const auto now = Clock::now();
        _awdld_in_step = has_fresh_master_sync(now) &&
                         awdl_plan::in_step(static_cast<int>(counter), master_eaw_at(now));
      }
    }

    if (len >= 24 && is_data(fc_of(f))) {
      if (!(f[4] & 1)) {
        _last_awdl_data_us = now_us();
        if (_pending_data.size() >= 4096) {
          _pending_data.pop_front();
          ++_tx_stale;
        }
        _pending_data.push_back(std::move(message));
      } else {
        if (_pending_mcast.size() >= 128) {
          _pending_mcast.pop_front();
          ++_tx_stale;
        }
        _pending_mcast.push_back(std::move(message));
      }
      return;
    }

    if (_pending_ctrl.size() >= 256) {
      _pending_ctrl.pop_front();
      ++_tx_stale;
    }
    _pending_ctrl.push_back(std::move(message));
  }

  void handle(ClientMsg &message) {
    const bool six = message.payload.size() == 6;
    if (message.type == RADIO_LINK_TX) {
      enqueue_tx(std::move(message));
      return;
    }
    if (message.type == kStaEthernet) {
      if (_sta) _sta->on_ethernet(message.payload.data(), message.payload.size());
      return;
    }
    if (message.type == kScanRequest) {
      start_scan(message.payload);
      return;
    }
    if (message.type == kRejoinRequest) {
      if (_sta) {
        say("event: wifi-stall");
        _sta->rejoin("the gateway stopped answering");
      }
      return;
    }
    if (message.type == RADIO_LINK_SET_ADDRESS && six) {
      std::memcpy(_own.data(), message.payload.data(), 6);
      _own_set = true;
      _identity_valid = false;
    } else if (message.type == RADIO_LINK_SET_BSSID_FILTER && six) {
      std::memcpy(_bssid.data(), message.payload.data(), 6);
      _bssid_set = _bssid != Mac{};
      _identity_valid = false;
    } else if (message.type == RADIO_LINK_SET_CHANNEL && message.payload.size() == 1 &&
               message.payload[0] != channel) {
      say("channel %u -> %u", channel, message.payload[0]);
      channel = message.payload[0];
      _identity_valid = false;
      _handshake_retries.clear();
      _peer_windows.clear();
      _awdld_in_step = false;
      _tcp_acks.clear();
      _hold_since = {};
      _hold_off_until = {};
      _mcast_hold_since = {};
      _mcast_hold_off_until = {};
    }
  }

  static bool extract_client_frame(const ClientMsg &m, const uint8_t *&f, size_t &len, size_t &rt) {
    if (m.payload.size() < 4) return false;
    rt = m.payload[2] | static_cast<size_t>(m.payload[3]) << 8;
    if (rt >= m.payload.size() || m.payload.size() - rt < 10) return false;
    f = m.payload.data() + rt;
    len = m.payload.size() - rt;
    return true;
  }

  bool trace_awdl_tcp(const char *dir, const uint8_t *f, size_t len) {
    awdl::TcpSegment tcp;
    if (!awdl::parse_awdl_tcp(f, len, tcp)) return false;
    if (_tcp_trace_count < 80) {
      ++_tcp_trace_count;
      const auto now = Clock::now();
      const int64_t arr_ms = (_arrived_awdl_at != Clock::time_point{} && now >= _arrived_awdl_at)
                                 ? std::chrono::duration_cast<std::chrono::milliseconds>(now - _arrived_awdl_at).count()
                                 : -1;
      const int64_t pos_ms = master_eaw_pos_ms(now);
      say("awdl-tcp %s ports=%u>%u flags=%02x seq=%u ack=%u bytes=%u retry=%u len=%zu arr=%lldms pos=%lldms sync=%u",
          dir, tcp.source, tcp.destination, tcp.flags, tcp.sequence, tcp.acknowledgment,
          tcp.payload_bytes, (f[1] & 0x08) ? 1u : 0u, len,
          static_cast<long long>(arr_ms), static_cast<long long>(pos_ms),
          _awdld_in_step ? 1u : 0u);
    }
    return true;
  }

  bool peer_window_open(const Mac &dst, Clock::time_point now) const {
    const auto it = _peer_windows.find(dst);
    if (it == _peer_windows.end()) return true;
    awdl::PeerTxWindow w = it->second;
    w.inherit_sync(_master_sync);
    if (w.last_data_rx != Clock::time_point{} && now >= w.last_data_rx &&
        now - w.last_data_rx < std::chrono::milliseconds(45)) {
      return true;
    }
    if (!w.valid(now) || !w.has_channel(channel)) return true;
    return w.can_send(now, channel, /*respect_doze=*/true);
  }

  bool can_send_unicast_data(const ClientMsg &message, Clock::time_point now) {
    const uint8_t *f = nullptr;
    size_t len = 0, rt = 0;
    if (!extract_client_frame(message, f, len, rt) || len < 24 ||
        std::memcmp(f + 16, kAwdlBssid, 6) != 0)
      return true;
    Mac dst{};
    std::memcpy(dst.data(), f + 4, 6);
    if (peer_window_open(dst, now)) {
      _hold_since = {};
      return true;
    }
    if (now < _hold_off_until) return true;
    if (_hold_since == Clock::time_point{}) {
      _hold_since = now;
      ++_window_holds;
      return false;
    }
    if (now - _hold_since >= std::chrono::milliseconds(1100)) {
      _hold_since = {};
      _hold_off_until = now + std::chrono::milliseconds(25);
      return true;
    }
    ++_window_holds;
    return false;
  }

  bool can_send_mcast_data(Clock::time_point now) {
    bool any_known = false;
    for (const auto &kv : _peer_windows) {
      awdl::PeerTxWindow w = kv.second;
      w.inherit_sync(_master_sync);
      if (!w.valid(now) || !w.has_channel(channel)) continue;
      any_known = true;
      if (w.can_send(now, channel, /*respect_doze=*/true)) {
        _mcast_hold_since = {};
        return true;
      }
    }
    if (!any_known) {
      _mcast_hold_since = {};
      return true;
    }
    if (now < _mcast_hold_off_until) return true;
    if (_mcast_hold_since == Clock::time_point{}) {
      _mcast_hold_since = now;
      ++_mcast_holds;
      return false;
    }
    if (now - _mcast_hold_since >= std::chrono::milliseconds(1100)) {
      _mcast_hold_since = {};
      _mcast_hold_off_until = now + std::chrono::milliseconds(25);
      return true;
    }
    ++_mcast_holds;
    return false;
  }

  void prune_stale_ctrl() {
    const auto now = Clock::now();
    while (!_pending_ctrl.empty() && now - _pending_ctrl.front().at > std::chrono::milliseconds(60)) {
      _pending_ctrl.pop_front();
      ++_tx_stale;
    }
  }

  bool send_pending_ctrl() {
    unsigned burst = 0;
    const auto now = Clock::now();
    while (!_pending_ctrl.empty()) {
      ClientMsg &message = _pending_ctrl.front();
      if (now - message.at > std::chrono::milliseconds(60)) {
        _pending_ctrl.pop_front();
        ++_tx_stale;
        continue;
      }
      if (!send_client_frame(message)) break;
      _pending_ctrl.pop_front();
      if (++burst >= 32) break;
    }
    return burst > 0;
  }

  bool send_pending_mcast() {
    unsigned burst = 0;
    const auto now = Clock::now();
    while (!_pending_mcast.empty()) {
      ClientMsg &message = _pending_mcast.front();
      if (now - message.at > std::chrono::milliseconds(1200)) {
        _pending_mcast.pop_front();
        ++_tx_stale;
        continue;
      }
      if (!can_send_mcast_data(now)) break;
      if (!send_client_frame(message)) break;
      _pending_mcast.pop_front();
      ++_tx_mcast;
      if (++burst >= 16) break;
    }
    return burst > 0;
  }

  bool send_pending_retries() {
    if (_handshake_retries.empty()) return false;
    bool did = false;
    const auto now = Clock::now();
    for (auto it = _handshake_retries.begin(); it != _handshake_retries.end();) {
      if (now >= it->second.expires || it->second.remaining == 0) {
        it = _handshake_retries.erase(it);
        continue;
      }
      if (now >= it->second.retry_after && peer_window_open(it->first, now)) {
        auto &r = it->second;
        if (r.rt + 1 < r.payload.size()) r.payload[r.rt + 1] |= 0x08;
        if (send_radiotap(r.payload.data(), r.payload.size())) {
          ++_tx_handshake_retry;
          _last_awdl_data_us = now_us();
          if (r.payload.size() > r.rt) {
            trace_awdl_tcp("TX-RETRY", r.payload.data() + r.rt, r.payload.size() - r.rt);
          }
          did = true;
          if (--r.remaining == 0) {
            it = _handshake_retries.erase(it);
            continue;
          }
          r.retry_after = now + std::chrono::milliseconds(25);
        }
      }
      ++it;
    }
    return did;
  }

  bool send_pending_data() {
    unsigned burst = 0;
    const auto now = Clock::now();
    while (!_pending_data.empty()) {
      ClientMsg &message = _pending_data.front();
      if (now - message.at > std::chrono::milliseconds(4000)) {
        _pending_data.pop_front();
        ++_tx_stale;
        continue;
      }
      const uint8_t *f = nullptr;
      size_t len = 0, rt = 0;
      if (extract_client_frame(message, f, len, rt) && _tcp_acks.is_outbound_acked(f, len)) {
        _pending_data.pop_front();
        continue;
      }
      if (!can_send_unicast_data(message, now)) break;
      if (!send_client_frame(message)) break;
      ++_tx_unicast;
      _last_awdl_data_us = now_us();
      if (f != nullptr) {
        trace_awdl_tcp("TX", f, len);
        awdl::TcpSegment tcp;
        if (awdl::parse_awdl_tcp(f, len, tcp)) {
          _tcp_acks.note_local_tx(tcp);
          if ((tcp.flags & 0x02u) != 0 && len >= 24 && std::memcmp(f + 16, kAwdlBssid, 6) == 0) {
            Mac dst{};
            std::memcpy(dst.data(), f + 4, 6);
            _handshake_retries[dst] = HandshakeRetry{
                message.payload, rt, now + std::chrono::milliseconds(1200),
                now + std::chrono::milliseconds(16), 3};
          }
        }
      }
      _pending_data.pop_front();
      if (++burst >= 64) break;
    }
    return burst > 0;
  }

  bool send_client_frame(const ClientMsg &message) {
    const std::vector<uint8_t> &payload = message.payload;
    if (payload.size() < 4) return true;
    const size_t rt = payload[2] | static_cast<size_t>(payload[3]) << 8;
    if (rt >= payload.size() || payload.size() - rt < 10) return true;
    const uint8_t *f = payload.data() + rt;
    const size_t len = payload.size() - rt;

    if (is_awdl(f, len)) {
      const auto now = Clock::now();
      if (_timeshare && station_on_air() && has_fresh_master_sync(now) &&
          awdl_plan::in_step(awdl_plan::frame_aw_counter(f, len), master_eaw_at(now))) {
        _rewritten.assign(f, f + len);
        if (awdl_plan::rewrite_frame(_rewritten.data(), len, _away, _sta_dev->channel())) {
          std::vector<uint8_t> out(payload.begin(), payload.begin() + rt);
          out.insert(out.end(), _rewritten.begin(), _rewritten.end());
          return send_radiotap(out.data(), out.size());
        }
      }
    }

    /* Ask the peer for a sending agreement once bulk data flows, and number
     * the frames under an open one. */
    if (_opt.aggregate && _own_set && len >= 24 && is_data(fc_of(f)) && !(f[4] & 1)) {
      Mac peer{};
      std::memcpy(peer.data(), f + 4, 6);
      if (std::memcmp(f + 16, kAwdlBssid, 6) == 0) {
        if (const auto ask = _outgoing.before_frame(peer, Clock::now())) {
          const Mac bssid = _bssid_set ? _bssid : Mac{kAwdlBssid[0], kAwdlBssid[1], kAwdlBssid[2],
                                                     kAwdlBssid[3], kAwdlBssid[4], kAwdlBssid[5]};
          const auto request = block_ack::request(peer, _own, bssid, 0, ask->dialog_token,
                                                  ask->start_sequence);
          send_radiotap(request.data(), request.size());
        }
        if (const auto seq = _outgoing.number(peer)) {
          const auto qos = as_qos_data(std::span<const uint8_t>(f, len), 0, *seq);
          if (!qos.empty()) {
            std::vector<uint8_t> out(payload.begin(), payload.begin() + rt);
            out.insert(out.end(), qos.begin(), qos.end());
            return send_radiotap(out.data(), out.size());
          }
        }
      }
    }
    return send_radiotap(payload.data(), payload.size());
  }

  bool send_radiotap(const uint8_t *message, size_t len) {
    if (_capture) _capture->transmitted(std::span<const uint8_t>(message, len));
    if (!_hw.transmit_radiotap(message, len)) {
      ++_tx_refused;
      return false;
    }
    ++_tx;
    return true;
  }

  void block_ack_action(const RxItem &item) {
    const uint8_t *f = item.data.data();
    const size_t len = item.data.size();
    const std::span<const uint8_t> frame(f, len);
    const Mac bssid = _bssid_set ? _bssid : Mac{kAwdlBssid[0], kAwdlBssid[1], kAwdlBssid[2],
                                                kAwdlBssid[3], kAwdlBssid[4], kAwdlBssid[5]};
    if (const auto request = block_ack::parse_request(frame, _own)) {
      const uint16_t window = block_ack::granted_frames(*request);
      const bool busy_other_tid =
          _rx_reorder.active() && _rx_reorder.peer() == request->peer && _rx_reorder.tid() != request->tid;
      if (!_opt.block_ack || busy_other_tid ||
          !_hw.accept_block_ack(request->peer, request->tid, request->start_sequence, window)) {
        const auto decline = decline_addba_response(*request, _own, bssid);
        send_radiotap(decline.data(), decline.size());
        if (++_addba_declined <= 5) {
          say("A-MPDU from %s declined (TID %u)", mac_str(request->peer.data()).c_str(), request->tid);
        }
        return;
      }
      const auto response = block_ack::response(*request, _own, bssid);
      send_radiotap(response.data(), response.size());
      _rx_reorder.start(request->peer, request->tid, request->start_sequence, _pipe);
      say("A-MPDU from %s accepted: TID %u, window %u", mac_str(request->peer.data()).c_str(),
          request->tid, window);
    } else if (const auto answer = block_ack::parse_response(frame, _own)) {
      if (!_opt.aggregate) return;
      if (const auto frames = _outgoing.answered(*answer)) {
        _hw.set_tx_ampdu(true);
        say("A-MPDU to %s agreed: window %u", mac_str(answer->peer.data()).c_str(), *frames);
      }
    } else if (const auto ended = block_ack::parse_delba(frame, _own)) {
      _hw.end_block_ack(ended->peer, ended->tid);
      if (ended->by_sender) _rx_reorder.stop(_pipe);
      else if (_outgoing.ended(*ended)) _hw.set_tx_ampdu(false);
      say("A-MPDU with %s ended by the peer (TID %u)", mac_str(ended->peer.data()).c_str(), ended->tid);
    }
  }

  /* ---- Station ---- */

  unsigned station_tick() {
    unsigned did = 0;
    _sta->tick(now_us());
    _sta_dev->tick();
    if (_sta_dev->ap()) std::memcpy(_sta_bssid.data(), _sta_dev->ap(), 6);
    RxFrame late{};
    while (_sta_dev->take(late)) {
      _sta->on_frame(late);
      ++did;
    }
    if (_sta->state() != _published_wifi) {
      _published_wifi = _sta->state();
      if (_published_wifi == WifiStation::State::Running) _running_since = Clock::now();
      if (_published_wifi == WifiStation::State::Failed && !_sta->unsupported().empty())
        say("event: wifi-unsupported %s", _sta->unsupported().c_str());
      say("event: wifi %s", _sta->state_name());
    }
    std::vector<uint8_t> answer;
    while (_sta->take_addba(answer)) {
      TxRate rate;
      _sta_dev->sta_transmit(answer.data(), answer.size(), rate,
                             answer.size() > 1 && (answer[1] & 0x40) != 0);
      ++did;
    }
    return did;
  }

  bool station_on_air() const { return _sta && _sta_dev && _sta_dev->joined(); }
  bool dual_channel_fast_retune() const {
    return _hw.is_8852b() && station_on_air() && _sta_dev->channel() != channel;
  }

  bool has_fresh_master_sync(Clock::time_point now) const {
    return _master_sync.sampled != Clock::time_point{} && now >= _master_sync.sampled &&
           now - _master_sync.sampled < std::chrono::seconds(5);
  }

  uint32_t master_eaw_at(Clock::time_point now) const {
    const auto period = _master_sync.eaw_period.count() > 0 ? _master_sync.eaw_period
                                                            : std::chrono::microseconds(64 * 1024);
    const auto elapsed = now - _master_sync.sampled + (period - _master_sync.remaining);
    return static_cast<uint32_t>((_master_sync.slot + elapsed / period) & 15u);
  }

  int64_t master_eaw_pos_ms(Clock::time_point now) const {
    if (!has_fresh_master_sync(now)) return -1;
    const auto period = _master_sync.eaw_period.count() > 0 ? _master_sync.eaw_period
                                                            : std::chrono::microseconds(64 * 1024);
    const auto elapsed = now - _master_sync.sampled + (period - _master_sync.remaining);
    return std::chrono::duration_cast<std::chrono::milliseconds>(elapsed % period).count();
  }

  unsigned schedule_entry_at(Clock::time_point probe, uint64_t probe_us) const {
    if (has_fresh_master_sync(probe) && _awdld_in_step) {
      return master_eaw_at(probe);
    }
    return _aw.entry(probe_us);
  }

  bool peer_active_on_awdl(Clock::time_point now, Clock::time_point probe) const {
    const uint64_t t = now_us();
    if (!_last_awdl_data_us || t - _last_awdl_data_us >= awdl_plan::kDataHoldUS) {
      return false;
    }
    for (const auto &kv : _peer_windows) {
      awdl::PeerTxWindow w = kv.second;
      if (w.last_data_rx != Clock::time_point{} && now >= w.last_data_rx &&
          now - w.last_data_rx < std::chrono::milliseconds(45)) {
        return true;
      }
      w.inherit_sync(_master_sync);
      if (!w.valid(now) || w.present_entries(channel) > 4) continue;
      const auto period = w.eaw_period.count() > 0 ? w.eaw_period
                                                   : std::chrono::microseconds(64 * 1024);
      const auto elapsed = probe - w.sampled + (period - w.remaining);
      const unsigned idx = static_cast<unsigned>((w.slot + elapsed / period) % 16);
      if (w.channels[idx] == channel) {
        return true;
      }
    }
    return false;
  }

  /* ---- The channel scheduler: AWDL and the 5 GHz station time-share ---- */

  unsigned schedule() {
    if (_scan.active) return scan_step();
    if (_last_move_us > 50000) {
      const uint64_t hold_us = (std::min)(_last_move_us * 2, uint64_t{350000});
      if (Clock::now() - _last_move_at < std::chrono::microseconds(hold_us)) {
        if (_sta_dev) _sta_dev->on_channel(station_on_air() && _hw.current_channel() == _sta_dev->channel());
        update_identity();
        return 0;
      }
    }
    uint8_t want = channel, want_width = width;
    _timeshare = false;
    if (station_only()) {
      if (_sta_dev && station_on_air()) {
        want = _sta_dev->channel();
        want_width = dual_channel_fast_retune() ? 20 : _sta_dev->width();
      }
      if (want > 14 && want >= 165) want_width = 20;
      return move_to(want, want_width);
    }
    if (_sta && station_on_air()) {
      const uint8_t s = _sta_dev->channel();
      const WifiStation::State state = _sta->state();
      const bool joining = state == WifiStation::State::Listening ||
                           state == WifiStation::State::Authenticating ||
                           state == WifiStation::State::Associating ||
                           state == WifiStation::State::Handshake;
      if (s == channel) {
        want = channel;
        want_width = _sta_dev->associated() ? (std::max)(width, _sta_dev->width()) : width;
      } else if (joining) {
        want = s;
        want_width = _sta_dev->width();
      } else if (state == WifiStation::State::Running &&
                 Clock::now() - _running_since < std::chrono::seconds(3)) {
        want = s;
        want_width = _sta_dev->width();
      } else if (state == WifiStation::State::Running) {
        _timeshare = true;
        const uint64_t t = now_us();
        plan(t, s);
        const bool on_router = (_hw.current_channel() == s);
        const uint64_t lookahead_us = _hw.is_8852b() ? (on_router ? 24000 : 16000) : 2000;
        const auto now = Clock::now();
        const auto probe = now + std::chrono::microseconds(lookahead_us);
        if (_away[schedule_entry_at(probe, t + lookahead_us)] && !peer_active_on_awdl(now, probe)) {
          want = s;
          want_width = _sta_dev->width();
        }
      }
    }
    if (dual_channel_fast_retune()) want_width = 20;
    if (want > 14 && want >= 165) want_width = 20;
    return move_to(want, want > 14 ? want_width : 20);
  }

  /* Which of the 16 entries go to the router. While AirDrop moves data the
   * plan's tables give AWDL most of them; otherwise Wi-Fi keeps 12. */
  void plan(uint64_t t, uint8_t station_channel) {
    const bool moving = _last_awdl_data_us && t - _last_awdl_data_us < awdl_plan::kDataHoldUS;
    _meter.note(t, _sta->rx_packets() + _sta->tx_packets(), _sta->rx_bytes() + _sta->tx_bytes());
    uint8_t away[16];
    if (!moving || !awdl_plan::plan_entries(true, station_channel, _sta_dev->width(), channel, true,
                                            _meter.cls, away)) {
      if (has_fresh_master_sync(Clock::now()) && _awdld_in_step) {
        std::memcpy(away, kNoPeerAway, 16);
      } else {
        std::memcpy(away, kBlindScanAway[(t / 2000000ULL) % 2u], 16);
      }
    }
    if (std::memcmp(away, _away, 16) != 0) {
      std::memcpy(_away, away, 16);
      unsigned n = 0;
      for (uint8_t a : away) n += a;
      if (n != _away_router_count || moving != _away_moving) {
        _away_router_count = static_cast<uint8_t>(n);
        _away_moving = moving;
        say("timeshare: %u of 16 entries on the router's channel %u (%s)", n, station_channel,
            moving ? "AirDrop moving data" : "AirDrop idle");
      }
    }
  }

  unsigned move_to(uint8_t want, uint8_t want_width) {
    const uint8_t at = _hw.current_channel();
    const bool at_router = station_on_air() && at == _sta_dev->channel();
    if (want == at && want_width == _hw.current_width_mhz() && !_move_failed) {
      if (_ps_asked) {
        _ps_asked = false;
        _hw.set_tx_kick_deferred(false);
        if (at_router && _sta_dev->associated() && _sta->state() == WifiStation::State::Running)
          _sta_dev->send_null(false);
        _hw.tx_kick();
      }
      if (_sta_dev) _sta_dev->on_channel(at_router);
      update_identity();
      return 0;
    }

    /* Leaving the AP: tell it we sleep (it buffers downlink frames while we
     * are away), hold the card's TX kick until the null frame is out. */
    const bool running = _sta && _sta->state() == WifiStation::State::Running;
    if (want != at && at_router && _sta_dev->associated() && running) {
      if (!_ps_asked) {
        _sta_dev->on_channel(false);
        _sta_dev->send_null(true);
        _hw.set_tx_kick_deferred(true);
        _hw.tx_kick();
        _ps_asked = true;
        _ps_at = Clock::now();
        return 1;
      }
      if (Clock::now() - _ps_at < std::chrono::milliseconds(8)) return 0;
    }
    _ps_asked = false;
    if (_sta_dev) _sta_dev->on_channel(false);
    const uint64_t f_now = _hw.tx_stats().tx_failed;
    if (f_now >= _last_hw_tx_failed) {
      const uint64_t df = f_now - _last_hw_tx_failed;
      if (at_router) _wifi_tx_failed += df;
      else _awdl_tx_failed += df;
      _last_hw_tx_failed = f_now;
    }
    const auto t0 = Clock::now();
    const bool ok = _hw.set_channel(want, want_width);
    const auto move_end = Clock::now();
    if (want == channel) _arrived_awdl_at = move_end;
    const uint64_t move_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(move_end - t0).count());
    _moves++;
    _move_us += move_us;
    _last_move_us = move_us;
    _last_move_at = move_end;
    _move_failed = !ok;
    if (!ok && _move_fail_logged++ < 5) say("channel move to %u failed", want);

    if (station_on_air() && want == _sta_dev->channel()) {
      _hw.set_identity(RtlIdentityMode::Station, _sta_bssid, 0);
      _identity_mode = RtlIdentityMode::Station;
      _identity_valid = true;
      _hw.set_tx_kick_deferred(false);
      _sta_dev->on_channel(true);
      if (_sta_dev->associated() && running && want != channel) _sta_dev->send_null(false);
      _hw.tx_kick();
    } else {
      update_identity();
      _hw.set_tx_kick_deferred(false);
      _hw.tx_kick();
    }
    return 1;
  }

  void update_identity() {
    if (_sta_dev && station_on_air() && _hw.current_channel() == _sta_dev->channel()) {
      if (!_identity_valid || _identity_mode != RtlIdentityMode::Station) {
        _hw.set_identity(RtlIdentityMode::Station, _sta_bssid, 0);
        _identity_mode = RtlIdentityMode::Station;
        _identity_valid = true;
      }
      return;
    }
    if (_own_set) {
      const Mac bssid = _bssid_set ? _bssid : Mac{kAwdlBssid[0], kAwdlBssid[1], kAwdlBssid[2],
                                                  kAwdlBssid[3], kAwdlBssid[4], kAwdlBssid[5]};
      if (!_identity_valid || _identity_mode != RtlIdentityMode::Awdl ||
          std::memcmp(_identity_bssid.data(), bssid.data(), 6) != 0) {
        if (!_hw.set_identity(RtlIdentityMode::Awdl, bssid, 0) && _identity_logged++ < 3)
          say("the card will not acknowledge frames for the client; peers will repeat everything");
        _identity_mode = RtlIdentityMode::Awdl;
        _identity_bssid = bssid;
        _identity_valid = true;
      }
    } else if (!_identity_valid || _identity_mode != RtlIdentityMode::Monitor) {
      _hw.set_identity(RtlIdentityMode::Monitor, Mac{}, 0);
      _identity_mode = RtlIdentityMode::Monitor;
      _identity_valid = true;
    }
  }

  /* ---- Scans for the service's Wi-Fi list ---- */

  struct Scan {
    bool active = false, ps_done = false;
    std::vector<uint8_t> channels, ssid;
    size_t next = 0;
    Clock::time_point until{}, started{};
    uint64_t frames = 0, beacons = 0;
    std::map<uint8_t, std::pair<uint64_t, uint64_t>> heard;
  } _scan;

  void start_scan(const std::vector<uint8_t> &ssid) {
    if (_scan.active) return;
    _scan = Scan{};
    _scan.active = true;
    _scan.ssid = ssid;
    _scan.started = Clock::now();
    for (uint8_t c = 36; c <= 64; c += 4) _scan.channels.push_back(c);
    for (uint8_t c = 100; c <= 144; c += 4) _scan.channels.push_back(c);
    for (uint8_t c = 149; c <= 165; c += 4) _scan.channels.push_back(c);
    say("event: scan-started");
  }

  unsigned scan_step() {
    const auto now = Clock::now();
    if (!_scan.ps_done) {
      const bool running = _sta && _sta->state() == WifiStation::State::Running;
      if (station_on_air() && running && _hw.current_channel() == _sta_dev->channel()) {
        if (!_ps_asked) {
          _sta_dev->send_null(true);
          _hw.set_tx_kick_deferred(true);
          _hw.tx_kick();
          _ps_asked = true;
          _ps_at = now;
          return 1;
        }
        if (now - _ps_at < std::chrono::milliseconds(8)) return 0;
      }
      _ps_asked = false;
      _hw.set_tx_kick_deferred(false);
      _scan.ps_done = true;
      if (_sta_dev) _sta_dev->on_channel(false);
      _hw.set_identity(RtlIdentityMode::Monitor, Mac{}, 0);
      _identity_mode = RtlIdentityMode::Monitor;
      _identity_valid = true;
    }
    if (_scan.until != Clock::time_point{} && now < _scan.until) return 0;
    if (_scan.next >= _scan.channels.size()) {
      _scan.active = false;
      std::string heard;
      for (const auto &[ch, counts] : _scan.heard)
        heard += " " + std::to_string(ch) + ":" + std::to_string(counts.first) + "/" +
                 std::to_string(counts.second);
      say("scan: %llu frames, %llu beacons or probe responses (channel:frames/beacons%s)",
          _scan.frames, _scan.beacons, heard.c_str());
      unsigned listed = 0;
      for (const auto &[bssid, b] : _bss) {
        if (b.seen < _scan.started || b.ssid.empty()) continue;
        std::string hex;
        char h[3];
        for (unsigned char c : b.ssid) {
          std::snprintf(h, sizeof(h), "%02x", c);
          hex += h;
        }
        say("event: bss %s %u %d %s %s", bssid.c_str(), b.channel, b.dbm, b.security.c_str(),
            hex.c_str());
        ++listed;
      }
      say("event: scan-done %u", listed);
      return 1;
    }
    const uint8_t ch = _scan.channels[_scan.next++];
    _hw.set_channel(ch, 20);
    if (!(ch >= 52 && ch <= 144)) probe(ch);
    _scan.until = now + std::chrono::milliseconds((ch >= 52 && ch <= 144) ? 250 : 150);
    return 1;
  }

  void probe(uint8_t ch) {
    std::vector<uint8_t> frame(24, 0);
    frame[0] = 0x40;
    std::memset(&frame[4], 0xff, 6);
    const Mac own = _own_set ? _own : _hw.hw_mac();
    std::memcpy(&frame[10], own.data(), 6);
    std::memset(&frame[16], 0xff, 6);
    _seq = static_cast<uint16_t>((_seq + 1) & 0xfff);
    frame[22] = static_cast<uint8_t>(_seq << 4);
    frame[23] = static_cast<uint8_t>(_seq >> 4);
    frame.push_back(0);
    frame.push_back(static_cast<uint8_t>(_scan.ssid.size()));
    frame.insert(frame.end(), _scan.ssid.begin(), _scan.ssid.end());
    if (ch <= 14)
      frame.insert(frame.end(), {1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24});
    else
      frame.insert(frame.end(), {1, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c});
    std::vector<uint8_t> message = rate_radiotap(12);
    message.insert(message.end(), frame.begin(), frame.end());
    _hw.transmit_radiotap(message.data(), message.size());
  }

  IRtlHw &_hw;
  PipeServer &_pipe;
  Options _opt;
  std::unique_ptr<FrameCapture> _capture;
  std::mutex _mutex;
  std::deque<ClientMsg> _inbox;
  std::deque<RxItem> _rx_queue;
  std::deque<ClientMsg> _pending_ctrl;
  std::deque<ClientMsg> _pending_mcast;
  std::deque<ClientMsg> _pending_data;
  uint64_t _client_gen = 0, _seen_client_gen = 0;
  uint64_t _inbox_dropped = 0, _rx_dropped = 0;

  Mac _own{}, _bssid{};
  bool _own_set = false, _bssid_set = false;
  std::vector<uint8_t> _rewritten;
  uint16_t _seq = 0;

  AwClock _aw;
  uint8_t _peer_seq[16] = {};
  unsigned _peer_seq_logged = 0;
  unsigned _peer5g = 0;
  awdl::PeerCountry _peer_country;
  awdl_plan::InfraMeter _meter;
  uint8_t _away[16] = {};
  uint8_t _away_router_count = 0xFF;
  bool _away_moving = false;
  bool _awdld_in_step = false;
  bool _timeshare = false, _ps_asked = false;
  Clock::time_point _ps_at{}, _running_since{}, _arrived_awdl_at{};

  awdl::SyncAnchor _master_sync{};
  std::map<Mac, awdl::PeerTxWindow> _peer_windows;
  awdl::TcpAckTracker _tcp_acks;
  Clock::time_point _hold_since{}, _hold_off_until{}, _mcast_hold_since{}, _mcast_hold_off_until{};
  struct HandshakeRetry {
    std::vector<uint8_t> payload;
    size_t rt = 0;
    Clock::time_point expires{}, retry_after{};
    unsigned remaining = 0;
  };
  std::map<Mac, HandshakeRetry> _handshake_retries;

  Mac _sta_bssid{};
  std::unique_ptr<RtlStation> _sta_dev;
  std::unique_ptr<WifiStation> _sta;
  WifiStation::State _published_wifi = WifiStation::State::Idle;

  RtlIdentityMode _identity_mode = RtlIdentityMode::Monitor;
  bool _identity_valid = false;
  Mac _identity_bssid{};
  unsigned _identity_logged = 0;

  OutgoingSession _outgoing;
  SessionReorder _rx_reorder;

  uint64_t _last_awdl_data_us = 0;
  uint64_t _rx = 0, _rx_awdl = 0, _rx_group_data = 0, _rx_on_awdl_ch = 0, _rx_to_us = 0, _rx_to_us_retry = 0;
  uint64_t _tx = 0, _tx_refused = 0, _tx_stale = 0;
  uint64_t _tx_unicast = 0, _tx_mcast = 0, _window_holds = 0, _mcast_holds = 0;
  uint64_t _tx_handshake_retry = 0, _addba_declined = 0;
  uint64_t _awdl_tx_failed = 0, _wifi_tx_failed = 0, _last_hw_tx_failed = 0;
  unsigned _tcp_trace_count = 0, _non_tcp_rx_logged = 0;
  uint64_t _moves = 0, _move_us = 0, _last_move_us = 0;
  Clock::time_point _last_move_at{};
  unsigned _move_fail_logged = 0;
  bool _move_failed = false;

  std::map<std::string, BssSeen> _bss;
};

/* ---- Self tests on the air ---- */

int test_rx(IRtlHw &hw, unsigned seconds) {
  std::atomic<uint64_t> total{0}, beacons{0}, awdl{0};
  std::atomic<uint8_t> channel{0};
  std::string error;
  if (!hw.start_rx(
          [&](const RtlRxFrame &f) {
            if (!f.data) return;
            ++total;
            channel = f.channel;
            if (f.len >= 24 && is_beacon(fc_of(f.data))) ++beacons;
            if (is_awdl(f.data, f.len)) ++awdl;
          },
          error)) {
    say("test-rx: %s", error.c_str());
    return 6;
  }
  const auto end = Clock::now() + std::chrono::seconds(seconds);
  while (Clock::now() < end && !g_stop) Sleep(1);
  hw.stop_rx();
  say("test-rx: %llu frames in %u s on channel %u: %llu beacons, %llu AWDL",
      total.load(), seconds, channel.load(), beacons.load(), awdl.load());
  return total ? 0 : 3;
}

int test_tx(IRtlHw &hw, unsigned seconds) {
  uint8_t frame[24 + 2 + 10] = {0x40};
  std::memset(frame + 4, 0xff, 6);
  const auto own = hw.hw_mac();
  std::memcpy(frame + 10, own.data(), 6);
  std::memset(frame + 16, 0xff, 6);
  const uint8_t rates[] = {1, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c};
  std::memcpy(frame + 26, rates, sizeof(rates));
  unsigned sent = 0;
  const auto end = Clock::now() + std::chrono::seconds(seconds);
  while (Clock::now() < end && !g_stop) {
    std::vector<uint8_t> message = rate_radiotap(12);
    message.insert(message.end(), frame, frame + sizeof(frame));
    if (hw.transmit_radiotap(message.data(), message.size())) ++sent;
    Sleep(250);
  }
  const RtlTxStats stats = hw.tx_stats();
  say("test-tx: %u broadcast probes queued; card reports %llu sent, %llu acked, %llu failed",
      sent, stats.tx_packets, stats.tx_ok, stats.tx_failed);
  return stats.tx_packets ? 0 : 5;
}

int test_switch(IRtlHw &hw, unsigned moves) {
  const uint8_t a = hw.current_channel();
  const uint8_t b = a == 149 ? 44 : 149;
  const uint8_t wa = hw.current_width_mhz();
  uint64_t total_us = 0, longest = 0;
  for (unsigned i = 0; i < moves && !g_stop; ++i) {
    const auto t0 = Clock::now();
    hw.set_channel(i % 2 ? a : b, wa);
    const auto us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count());
    total_us += us;
    if (us > longest) longest = us;
    Sleep(20);
  }
  hw.set_channel(a, wa);
  say("test-switch: %u moves %u<->%u: %llu us average, %llu us longest", moves, a, b,
      moves ? total_us / moves : 0ull, longest);
  return 0;
}

} // namespace

int main(int argc, char **argv) {
  const auto options = parse_options(argc, argv);
  if (!options) {
    std::fprintf(stderr,
                 "usage: %s <channel> [--width 20|40|80] [--country CC] [--sta-config FILE] "
                 "[--capture file.pcap] [--no-block-ack] [--retries 0..62] "
                 "[--data-rate auto|client|MCS7/20] [--no-aggregate] [--no-quick-submit] "
                 "[--run-for SECONDS]\n",
                 argv[0]);
    return 2;
  }
  SetConsoleCtrlHandler(on_console, TRUE);
  timeBeginPeriod(1);
  SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);

  auto hw = create_devourer_hw();
  if (!hw) {
    say("bring-up failed: no RTL hardware backend");
    timeEndPeriod(1);
    return 1;
  }
  std::string error;
  if (!hw->open(error)) {
    say("bring-up failed: %s", error.c_str());
    timeEndPeriod(1);
    return 1;
  }
  Options run_opt = *options;
  StaConfig sta_cfg{};
  std::string sta_err;
  bool sta_requested = false;
  bool sta_loaded = false;
  if (!run_opt.sta_config.empty() && !run_opt.test_rx && !run_opt.test_tx &&
      !run_opt.test_switch && !run_opt.test_sta) {
    sta_requested = true;
    sta_loaded = sta_cfg.load(run_opt.sta_config, sta_err);
    /* The file holds the Wi-Fi password: gone once read. */
    DeleteFileA(run_opt.sta_config.c_str());
    if (sta_loaded && hw->is_8852b() && !run_opt.station_24ghz &&
        sta_cfg.channel > 14 && sta_cfg.channel != run_opt.channel) {
      run_opt.width = 20;
      sta_cfg.max_width = 20;
      say("station: 8852BE dual-channel concurrent uses 20 MHz for fast RF retune (ch %u <-> ch %u)",
          sta_cfg.channel, run_opt.channel);
    }
  }
  if (hw->is_8852b() || sta_requested) {
    run_opt.aggregate = false;
  }
  const auto tune_t0 = Clock::now();
  if (!hw->set_channel(run_opt.channel, run_opt.width)) {
    say("bring-up failed: cannot set channel %u at %u MHz", run_opt.channel, run_opt.width);
    hw->close();
    timeEndPeriod(1);
    return 1;
  }
  say("initial tune ch %u (%u MHz) in %llu ms", run_opt.channel, run_opt.width,
      static_cast<unsigned long long>(
          std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - tune_t0).count()));
  say("RTL %s, MAC %s", hw->is_8852b() ? "8852BE" : "8852CE", mac_str(hw->hw_mac().data()).c_str());

  int rc = 0;
  if (run_opt.test_rx) {
    rc = test_rx(*hw, run_opt.test_rx);
  } else if (run_opt.test_tx) {
    rc = test_tx(*hw, run_opt.test_tx);
  } else if (run_opt.test_switch) {
    rc = test_switch(*hw, run_opt.test_switch);
  } else if (run_opt.test_sta) {
    say("test-sta: use --sta-config with a real 5 GHz network");
    rc = 0;
  } else {
    PipeServer pipe(RADIO_LINK_PIPE_NAME, stopping, true);
    if (!pipe.valid()) {
      say("bring-up failed: cannot create %s (%lu): already running?", RADIO_LINK_PIPE_NAME,
          GetLastError());
      hw->close();
      timeEndPeriod(1);
      return 1;
    }
    Relay relay(*hw, pipe, run_opt);
    relay.channel = run_opt.channel;
    relay.width = run_opt.width;

    std::thread reader([&] {
      while (!g_stop && pipe.wait_for_client()) {
        const uint8_t shm_flag = pipe.shm_cap_flag();
        radio_link_hello hello{RADIO_LINK_VERSION, relay.channel, relay.width, {shm_flag, 0}};
        if (!pipe.send_hello(hello)) {
          pipe.drop_client();
          continue;
        }
        say("client connected (shm=%u)", static_cast<unsigned>(shm_flag));
        radio_link_header header{};
        while (!g_stop && pipe.read_exact(&header, sizeof(header))) {
          if (header.length > RADIO_LINK_MAX_PAYLOAD) break;
          ClientMsg message;
          message.type = header.type;
          message.payload.resize(header.length);
          if (header.length && !pipe.read_exact(message.payload.data(), header.length)) break;
          message.at = Clock::now();
          relay.push(std::move(message));
        }
        pipe.drop_client();
        relay.client_gone();
        say("client gone");
      }
    });

    std::thread tap_thread;
    if (sta_requested) {
      if (!sta_loaded) {
        say("station config: %s", sta_err.c_str());
        say("event: wifi failed");
      } else if (relay.start_station(sta_cfg)) {
        WifiStation *station = relay.station();
        tap_thread = std::thread([&relay, station] {
          std::vector<uint8_t> eth;
          while (!g_stop) {
            if (!station->tap().read(eth, 200)) {
              Sleep(20);
              continue;
            }
            if (!eth.empty()) relay.push({kStaEthernet, eth});
          }
        });
      }
    }

    /* The service's Wi-Fi scans and rejoins, as the Intel radio takes them. */
    std::thread([&relay] {
      char line[128];
      while (!g_stop && std::fgets(line, sizeof(line), stdin)) {
        line[std::strcspn(line, "\r\n")] = 0;
        if (std::strcmp(line, "quit") == 0) {
          g_stop = true;
          break;
        }
        if (std::strcmp(line, "panel-open") == 0 || std::strcmp(line, "panel-closed") == 0) {
          g_panel_open.store(std::strcmp(line, "panel-open") == 0, std::memory_order_relaxed);
          continue;
        }
        if (std::strncmp(line, "rejoin", 6) == 0) {
          relay.push({kRejoinRequest, {}});
          continue;
        }
        if (std::strncmp(line, "scan", 4) != 0) continue;
        std::vector<uint8_t> ssid;
        for (const char *h = line + 4; *h;) {
          if (*h == ' ') {
            ++h;
            continue;
          }
          if (!std::isxdigit(static_cast<unsigned char>(h[0])) ||
              !std::isxdigit(static_cast<unsigned char>(h[1])))
            break;
          const char b[3] = {h[0], h[1], 0};
          if (ssid.size() < 32) ssid.push_back(static_cast<uint8_t>(std::strtoul(b, nullptr, 16)));
          h += 2;
        }
        relay.push({kScanRequest, ssid});
      }
      if (GetFileType(GetStdHandle(STD_INPUT_HANDLE)) == FILE_TYPE_PIPE) {
        g_stop = true;
      }
    }).detach();

    std::thread timer;
    if (run_opt.run_for)
      timer = std::thread([seconds = run_opt.run_for] {
        const auto end = Clock::now() + std::chrono::seconds(seconds);
        while (!g_stop && Clock::now() < end) Sleep(100);
        g_stop = true;
      });

    say("ready on channel %u, waiting for a client", run_opt.channel);
    relay.run();
    relay.report();
    g_stop = true;
    reader.join();
    if (tap_thread.joinable()) tap_thread.join();
    if (timer.joinable()) timer.join();
    if (WifiStation *station = relay.station()) station->stop();
  }
  hw->stop_rx();
  hw->close();
  timeEndPeriod(1);
  return g_card_dead ? 3 : rc;
}
