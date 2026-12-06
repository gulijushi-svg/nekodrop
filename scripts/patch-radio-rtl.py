# Applies nekodrop's changes to winawdl's RTL8852CE radio daemon sources
# (radio/winawdl_radio.cpp) before they are built.
# Usage: python patch-radio-rtl.py <winawdl folder>
#
# - The radio reports the iPhone's 5 GHz AWDL channel (#32).  nekodrop starts
#   every card on channel 6 and moves to the phone's 44 or 149 when the radio
#   says "event: peer-channel N", as the Intel and MediaTek radios do.  This
#   radio never said it, so the RTL8852CE stayed on 2.4 GHz channel 6 at
#   20 MHz, where the phone spends only a few slots: 1 MB to an iPhone took
#   about 30 s and often failed.  winawdl itself runs this card on channel 44
#   (9-14 MB/s sending).  The channel comes from the sequence in the phone's
#   AWDL frames (TLV 18), by the rule of iwxradio/src/awdl_policy.h
#   peer_channel(); the receive thread notes it, the pipe thread logs it.
#   2.1.0 still never moved: the radio now also logs each new sequence it
#   reads (at most 20 a run), so the next report shows what the phone names.
#
# - Low DMA pages on PCs with much RAM (#148).  devourer needs one 2 MiB block,
#   or 512 single pages, below 4 GiB.  When no such block is free it asked
#   Windows for at most 2 GiB of single pages and gave them back, but on a
#   freshly booted 32-128 GiB PC Windows hands out the highest pages first, so
#   none of them was low and bring-up failed about 9 times in 10.  It now keeps
#   asking, holding what it got, until enough low pages are in hand or only a
#   small reserve of free memory is left, as mtradio/src/dma.cpp does (#138).
#
# Idempotent; exits with an error when the source no longer matches.
import pathlib
import sys

NL = chr(10)
radio = pathlib.Path(sys.argv[1]) / 'radio' / 'winawdl_radio.cpp'
text = radio.read_text(encoding='utf-8')
MARKER = 'nekodrop (#32)'

HELPER = NL.join([
    '/* nekodrop (#32): the phone\'s 5 GHz AWDL channel, 44 or 149 (0 if neither),',
    ' * from the channel sequence (TLV 18) of an AWDL action frame. The same rule',
    ' * as nekodrop\'s iwxradio/src/awdl_policy.h peer_channel(): slots 6, 7, 14',
    ' * and 15 are the phone\'s own Wi-Fi, and 44 wins over 149. The receive',
    ' * thread notes a change, the pipe thread logs it for the service. */',
    'namespace nekodrop {',
    'std::atomic<unsigned> peer_channel_news{0};',
    'unsigned peer_channel_told = 0; /* receive thread only */',
    '/* The last sequence seen, for the log (2.1.0 never moved off 6 and its log',
    ' * could not say why, #32): 16 channel numbers packed in two words. */',
    'std::atomic<uint64_t> seq_lo{0}, seq_hi{0};',
    'std::atomic<bool> seq_news{false};',
    'uint64_t seq_told_lo = 0, seq_told_hi = 0; /* receive thread only */',
    'unsigned seq_logged = 0; /* pipe thread only */',
    '',
    'unsigned peer_channel(std::span<const uint8_t> f) {',
    '  if (f.size() < 40 || f[0] != 0xd0 || f[24] != 0x7f || f[25] != 0x00 ||',
    '      f[26] != 0x17 || f[27] != 0xf2 || f[28] != 0x08)',
    '    return 0;',
    '  uint8_t seq[16] = {};',
    '  bool found = false;',
    '  for (size_t i = 40; i + 3 <= f.size();) {',
    '    const size_t value = size_t(f[i + 1]) | size_t(f[i + 2]) << 8;',
    '    if (i + 3 + value > f.size()) return 0;',
    '    if (f[i] == 18) {',
    '      if (value < 6 + 32) return 0;',
    '      for (size_t n = 0; n < 16; ++n) seq[n] = f[i + 3 + 6 + 2 * n];',
    '      found = true;',
    '      break;',
    '    }',
    '    i += 3 + value;',
    '  }',
    '  if (!found) return 0;',
    '  uint64_t lo = 0, hi = 0;',
    '  for (size_t n = 0; n < 8; ++n) {',
    '    lo |= uint64_t(seq[n]) << (8 * n);',
    '    hi |= uint64_t(seq[n + 8]) << (8 * n);',
    '  }',
    '  if (lo != seq_told_lo || hi != seq_told_hi) {',
    '    seq_told_lo = lo;',
    '    seq_told_hi = hi;',
    '    seq_lo = lo;',
    '    seq_hi = hi;',
    '    seq_news = true;',
    '  }',
    '  const auto names = [&seq](unsigned ch, bool wifi_too) {',
    '    const auto at = [&seq](size_t n) { return unsigned(seq[n]); };',
    '    if (!wifi_too && (at(6) == ch || at(7) == ch || at(14) == ch || at(15) == ch))',
    '      return false;',
    '    for (size_t n = 0; n < 16; ++n)',
    '      if ((n & 7) < 6 && at(n) == ch) return true;',
    '    return false;',
    '  };',
    '  const bool names149 = names(149, false);',
    '  if (names(44, !names149)) return 44;',
    '  return names149 ? 149u : 0u;',
    '}',
    '} // namespace nekodrop',
    '',
    '',
])

RX_OLD = '  if (packet.RxAtrib.crc_err) return;' + NL + '  note_station(frame, session);' + NL
RX_NEW = NL.join([
    '  if (packet.RxAtrib.crc_err) return;',
    '  const auto body = (packet.RxAtrib.fcs_present && frame.size() >= 44) ? frame.first(frame.size() - 4) : frame;',
    '  if (const unsigned ch = nekodrop::peer_channel(body);',
    '      ch && ch != nekodrop::peer_channel_told) { /* nekodrop (#32) */',
    '    nekodrop::peer_channel_told = ch;',
    '    nekodrop::peer_channel_news = ch;',
    '  }',
    '  note_station(frame, session);',
    '',
])

LOOP_OLD = '    messages++;' + NL + '    untold++;' + NL
LOOP_NEW = NL.join([
    '    messages++;',
    '    untold++;',
    '    /* Must be warn: winawdl_radio raises logger level to Warn during serve_client (#32). */',
    '    if (const unsigned ch = nekodrop::peer_channel_news.exchange(0)) /* nekodrop (#32) */',
    '      logger->warn("radio: event: peer-channel {}", ch);',
    '    if (nekodrop::seq_news.exchange(false) && nekodrop::seq_logged < 20) { /* nekodrop (#32) */',
    '      nekodrop::seq_logged++;',
    '      const uint64_t lo = nekodrop::seq_lo, hi = nekodrop::seq_hi;',
    '      std::string seq;',
    '      for (unsigned n = 0; n < 16; ++n)',
    '        seq += (n ? " " : "") + std::to_string(unsigned(((n < 8 ? lo : hi) >> (8 * (n & 7))) & 0xff));',
    '      logger->warn("radio: peer sequence {}", seq);',
    '    }',
    '',
])

FWD = 'void forward_received(const Packet &packet, PipeServer &pipe, Session &session,'


# #148: devourer's low single pages (upstream/devourer/src/PcieTransportWin.cpp).
pcie = pathlib.Path(sys.argv[1]) / 'upstream' / 'devourer' / 'src' / 'PcieTransportWin.cpp'
ptext = pcie.read_text(encoding='utf-8')
PCIE_MARKER = 'nekodrop (#148)'
PCIE_OLD = NL.join([
    '    for (size_t request : kPageRequests) {',
    '      if (_os->blocks.empty() || !_os->head.empty())',
    '        break;',
    '      std::vector<ULONG_PTR> frames = allocate_pages(request);',
    '      const auto low = std::count_if(',
    '          frames.begin(), frames.end(),',
    '          [](ULONG_PTR frame) { return frame < kFrameAt4GiB; });',
    '      _logger->info("PcieTransport: of {} single pages, {} are below 4 GiB "',
    '                    "({} wanted)",',
    '                    frames.size(), low, head_pages);',
    '      _os->head = take_lowest_blocks(frames, head_pages, 1, kFrameAt4GiB);',
    '      free_blocks(frames);',
    '    }',
    '',
])
PCIE_NEW = NL.join([
    '    /* nekodrop (#148): Windows hands out the highest pages first, so on a',
    '     * PC with much free RAM a fixed number of single pages held none below',
    '     * 4 GiB. Keep asking, holding every page got, until enough low ones are',
    '     * in hand or only a small reserve of free memory is left; then keep the',
    '     * lowest and give the rest back (as nekodrop\'s mtradio/src/dma.cpp). */',
    '    constexpr uint64_t kReserveBytes = uint64_t{256} << 20;',
    '    constexpr size_t kMaxAsk = size_t{1} << 16, kMinAsk = 1024; /* 256 MiB, 4 MiB */',
    '    for (int attempt = 0; attempt < 2 && !_os->blocks.empty() && _os->head.empty(); attempt++) {',
    '      if (attempt) Sleep(150);',
    '      std::vector<ULONG_PTR> held;',
    '      size_t low = 0, ask = kMaxAsk;',
    '      while (low < head_pages) {',
    '        MEMORYSTATUSEX ms{};',
    '        ms.dwLength = sizeof(ms);',
    '        if (GlobalMemoryStatusEx(&ms)) {',
    '          if (ms.ullAvailPhys <= kReserveBytes) break;',
    '          const size_t budget = static_cast<size_t>((ms.ullAvailPhys - kReserveBytes) / kPageBytes);',
    '          if (budget == 0) break;',
    '          if (ask > budget) ask = budget < kMinAsk ? kMinAsk : budget;',
    '        }',
    '        std::vector<ULONG_PTR> frames = allocate_pages(ask);',
    '        if (frames.empty()) {',
    '          if (ask > kMinAsk) { ask /= 2; continue; }',
    '          break;',
    '        }',
    '        for (ULONG_PTR frame : frames) low += frame < kFrameAt4GiB;',
    '        held.insert(held.end(), frames.begin(), frames.end());',
    '      }',
    '      _logger->info("PcieTransport: of {} single pages, {} are below 4 GiB "',
    '                    "({} wanted)",',
    '                    held.size(), low, head_pages);',
    '      _os->head = take_lowest_blocks(held, head_pages, 1, kFrameAt4GiB);',
    '      free_blocks(held);',
    '    }',
    '',
])
if PCIE_MARKER in ptext or 'GlobalMemoryStatusEx' in ptext:
    print('PcieTransportWin.cpp: already patched')
else:
    if ptext.count(PCIE_OLD) != 1:
        sys.exit('PcieTransportWin.cpp: the single-page fallback moved; update patch-radio-rtl.py')
    pcie.write_text(ptext.replace(PCIE_OLD, PCIE_NEW), encoding='utf-8')
    print('PcieTransportWin.cpp: low DMA pages found on PCs with much RAM (#148)')

# #205: an RTL8852CE PC heard the iPhone's AWDL frames but listed nothing;
# its awdld counted almost only unicast data (325 of 334) where an MT7922 PC
# counts mostly group-addressed data (mDNS, 119 of 128). Count the
# group-addressed data frames the card hands over, and say it when the client
# goes, so a report tells whether the card drops them or the phone sent none.
GROUP_MARKER = 'nekodrop (#205)'
GROUP_FIELD_OLD = '  std::atomic<uint64_t> for_us_retried{0};' + NL + '};' + NL
GROUP_FIELD_NEW = ('  std::atomic<uint64_t> for_us_retried{0};' + NL +
                   '  std::atomic<uint64_t> group_data{0}; /* nekodrop (#205) */' + NL + '};' + NL)
GROUP_RX_OLD = '    if (frame[1] & kRetryFlag) session.for_us_retried++;' + NL + '  }' + NL
GROUP_RX_NEW = ('    if (frame[1] & kRetryFlag) session.for_us_retried++;' + NL + '  }' + NL +
                '  if ((frame[0] & kFrameTypeMask) == kFrameTypeData &&' + NL +
                '      (frame[kReceiverOffset] & kGroupAddressBit))' + NL +
                '    session.group_data++;' + NL)
GROUP_LOG_OLD = '                 session.reorder.waited());' + NL
GROUP_LOG_NEW = ('                 session.reorder.waited());' + NL +
                 '    logger->warn("radio: received {} group-addressed data frames (mDNS and the like)",' + NL +
                 '                 session.group_data.load());' + NL)
if GROUP_MARKER in text:
    print('winawdl_radio.cpp: group data already counted')
else:
    for what, old in (('the session counters', GROUP_FIELD_OLD), ('the data frame count', GROUP_RX_OLD),
                      ('the client-gone summary', GROUP_LOG_OLD)):
        if text.count(old) != 1:
            sys.exit(f'winawdl_radio.cpp: {what} moved; update patch-radio-rtl.py (#205)')
    text = text.replace(GROUP_FIELD_OLD, GROUP_FIELD_NEW).replace(GROUP_RX_OLD, GROUP_RX_NEW).replace(GROUP_LOG_OLD, GROUP_LOG_NEW)
    radio.write_text(text, encoding='utf-8')
    print('winawdl_radio.cpp: counts group-addressed data frames (#205)')

if MARKER in text:
    print('winawdl_radio.cpp: already patched')
else:
    for what, old in (('forward_received', FWD), ('the receive check', RX_OLD), ('the pipe loop', LOOP_OLD)):
        if text.count(old) != 1:
            sys.exit(f'winawdl_radio.cpp: {what} moved; update patch-radio-rtl.py')
    text = text.replace(FWD, HELPER + FWD).replace(RX_OLD, RX_NEW).replace(LOOP_OLD, LOOP_NEW)
    radio.write_text(text, encoding='utf-8')
    print('winawdl_radio.cpp: the radio reports the phone\'s 5 GHz AWDL channel')

# Enable RTL8852BE (DEVOURER_KESTREL_8852B=ON) in winawdl/radio/CMakeLists.txt.
cmake = pathlib.Path(sys.argv[1]) / 'radio' / 'CMakeLists.txt'
ctext = cmake.read_text(encoding='utf-8')
CMAKE_OLD = ('             JAGUAR3_8822E 8733B KESTREL_8852B)' + NL +
             '    set(DEVOURER_${chip} OFF CACHE BOOL "" FORCE)' + NL +
             'endforeach()' + NL +
             'set(DEVOURER_KESTREL_8852C ON CACHE BOOL "" FORCE)')
CMAKE_NEW = ('             JAGUAR3_8822E 8733B)' + NL +
             '    set(DEVOURER_${chip} OFF CACHE BOOL "" FORCE)' + NL +
             'endforeach()' + NL +
             'set(DEVOURER_KESTREL_8852B ON CACHE BOOL "" FORCE)' + NL +
             'set(DEVOURER_KESTREL_8852C ON CACHE BOOL "" FORCE)')
if 'set(DEVOURER_KESTREL_8852B ON' in ctext:
    print('radio/CMakeLists.txt: DEVOURER_KESTREL_8852B already enabled')
else:
    if ctext.count(CMAKE_OLD) != 1:
        sys.exit('radio/CMakeLists.txt: KESTREL options moved; update patch-radio-rtl.py')
    cmake.write_text(ctext.replace(CMAKE_OLD, CMAKE_NEW), encoding='utf-8')
    print('radio/CMakeLists.txt: enabled DEVOURER_KESTREL_8852B for RTL8852BE')

# Keep on-die Bluetooth alive on RTL8852BE PCIe combo cards (upstream/devourer/src/kestrel/HalKestrel.cpp).
hal = pathlib.Path(sys.argv[1]) / 'upstream' / 'devourer' / 'src' / 'kestrel' / 'HalKestrel.cpp'
htext = hal.read_text(encoding='utf-8')
BT_MARKER = 'nekodrop (8852BE BT coex)'
DEINIT_OLD = NL.join([
    'void HalKestrel::pcie_deinit() {',
    '  /* rtw89_pci_ops_deinit: LTR off, DMA stopped, indices cleared. The rtw89',
])
DEINIT_NEW = NL.join([
    'void HalKestrel::pcie_deinit() {',
    '  /* nekodrop (8852BE BT coex): release BT/WL coexistence ownership on 8852B',
    '   * combo cards before stopping DMA so on-die Bluetooth regains the RF. */',
    '  if (_variant != ChipVariant::C8852C && _pcie) {',
    '    namespace r = kestrel::reg;',
    '    write_lte(r::R_AX_LTE_SW_CFG_1,',
    '              r::B_AX_GNT_WL_RFC_S0_SW_CTRL | r::B_AX_GNT_WL_BB_S0_SW_CTRL |',
    '                  r::B_AX_GNT_BT_RFC_S0_SW_VAL | r::B_AX_GNT_BT_RFC_S0_SW_CTRL |',
    '                  r::B_AX_GNT_BT_BB_S0_SW_VAL | r::B_AX_GNT_BT_BB_S0_SW_CTRL |',
    '                  r::B_AX_GNT_WL_RFC_S1_SW_CTRL | r::B_AX_GNT_WL_BB_S1_SW_CTRL |',
    '                  r::B_AX_GNT_BT_RFC_S1_SW_VAL | r::B_AX_GNT_BT_RFC_S1_SW_CTRL |',
    '                  r::B_AX_GNT_BT_BB_S1_SW_VAL | r::B_AX_GNT_BT_BB_S1_SW_CTRL);',
    '    write_lte(r::R_AX_LTE_SW_CFG_2,',
    '              r::B_AX_GNT_WL_RX_SW_CTRL | r::B_AX_GNT_WL_TX_SW_CTRL |',
    '                  r::B_AX_GNT_BT_RX_SW_VAL | r::B_AX_GNT_BT_RX_SW_CTRL |',
    '                  r::B_AX_GNT_BT_TX_SW_VAL | r::B_AX_GNT_BT_TX_SW_CTRL);',
    '    const uint8_t sdio3 = _device.rtw_read8(r::R_AX_SYS_SDIO_CTRL + 3);',
    '    _device.rtw_write8(r::R_AX_SYS_SDIO_CTRL + 3,',
    '                       static_cast<uint8_t>(sdio3 & ~(1u << 2)));',
    '  }',
    '  /* rtw89_pci_ops_deinit: LTR off, DMA stopped, indices cleared. The rtw89',
])
COEX_OLD = NL.join([
    '  if (_variant != ChipVariant::C8852C) {',
    '    write_lte(r::R_AX_LTE_SW_CFG_1,',
    '              r::B_AX_GNT_WL_RFC_S0_SW_VAL | r::B_AX_GNT_WL_RFC_S0_SW_CTRL |',
    '                  r::B_AX_GNT_WL_BB_S0_SW_VAL | r::B_AX_GNT_WL_BB_S0_SW_CTRL |',
    '                  r::B_AX_GNT_BT_RFC_S0_SW_CTRL | r::B_AX_GNT_BT_BB_S0_SW_CTRL |',
    '                  r::B_AX_GNT_WL_RFC_S1_SW_VAL | r::B_AX_GNT_WL_RFC_S1_SW_CTRL |',
    '                  r::B_AX_GNT_WL_BB_S1_SW_VAL | r::B_AX_GNT_WL_BB_S1_SW_CTRL |',
    '                  r::B_AX_GNT_BT_RFC_S1_SW_CTRL | r::B_AX_GNT_BT_BB_S1_SW_CTRL);',
    '    /* (WL_RX_CTRL is preserved-if-set in the vendor; the CTRL_2=0 write above',
    '     * just cleared it, so it folds to 0 here.) */',
    '    write_lte(r::R_AX_LTE_SW_CFG_2,',
    '              r::B_AX_GNT_WL_RX_SW_VAL | r::B_AX_GNT_WL_RX_SW_CTRL |',
    '                  r::B_AX_GNT_WL_TX_SW_VAL | r::B_AX_GNT_WL_TX_SW_CTRL |',
    '                  r::B_AX_GNT_BT_RX_SW_CTRL | r::B_AX_GNT_BT_TX_SW_CTRL);',
    '  }',
])
COEX_NEW = NL.join([
    '  if (_variant != ChipVariant::C8852C) {',
    '    if (_pcie) {',
    '      write_lte(r::R_AX_LTE_SW_CFG_1,',
    '                r::B_AX_GNT_WL_RFC_S0_SW_VAL | r::B_AX_GNT_WL_RFC_S0_SW_CTRL |',
    '                    r::B_AX_GNT_WL_BB_S0_SW_VAL | r::B_AX_GNT_WL_BB_S0_SW_CTRL |',
    '                    r::B_AX_GNT_BT_RFC_S0_SW_VAL | r::B_AX_GNT_BT_RFC_S0_SW_CTRL |',
    '                    r::B_AX_GNT_BT_BB_S0_SW_VAL | r::B_AX_GNT_BT_BB_S0_SW_CTRL |',
    '                    r::B_AX_GNT_WL_RFC_S1_SW_VAL | r::B_AX_GNT_WL_RFC_S1_SW_CTRL |',
    '                    r::B_AX_GNT_WL_BB_S1_SW_VAL | r::B_AX_GNT_WL_BB_S1_SW_CTRL |',
    '                    r::B_AX_GNT_BT_RFC_S1_SW_VAL | r::B_AX_GNT_BT_RFC_S1_SW_CTRL |',
    '                    r::B_AX_GNT_BT_BB_S1_SW_VAL | r::B_AX_GNT_BT_BB_S1_SW_CTRL);',
    '      write_lte(r::R_AX_LTE_SW_CFG_2,',
    '                r::B_AX_GNT_WL_RX_SW_VAL | r::B_AX_GNT_WL_RX_SW_CTRL |',
    '                    r::B_AX_GNT_WL_TX_SW_VAL | r::B_AX_GNT_WL_TX_SW_CTRL |',
    '                    r::B_AX_GNT_BT_RX_SW_VAL | r::B_AX_GNT_BT_RX_SW_CTRL |',
    '                    r::B_AX_GNT_BT_TX_SW_VAL | r::B_AX_GNT_BT_TX_SW_CTRL);',
    '    } else {',
    '      write_lte(r::R_AX_LTE_SW_CFG_1,',
    '                r::B_AX_GNT_WL_RFC_S0_SW_VAL | r::B_AX_GNT_WL_RFC_S0_SW_CTRL |',
    '                    r::B_AX_GNT_WL_BB_S0_SW_VAL | r::B_AX_GNT_WL_BB_S0_SW_CTRL |',
    '                    r::B_AX_GNT_BT_RFC_S0_SW_CTRL | r::B_AX_GNT_BT_BB_S0_SW_CTRL |',
    '                    r::B_AX_GNT_WL_RFC_S1_SW_VAL | r::B_AX_GNT_WL_RFC_S1_SW_CTRL |',
    '                    r::B_AX_GNT_WL_BB_S1_SW_VAL | r::B_AX_GNT_WL_BB_S1_SW_CTRL |',
    '                    r::B_AX_GNT_BT_RFC_S1_SW_CTRL | r::B_AX_GNT_BT_BB_S1_SW_CTRL);',
    '      /* (WL_RX_CTRL is preserved-if-set in the vendor; the CTRL_2=0 write above',
    '       * just cleared it, so it folds to 0 here.) */',
    '      write_lte(r::R_AX_LTE_SW_CFG_2,',
    '                r::B_AX_GNT_WL_RX_SW_VAL | r::B_AX_GNT_WL_RX_SW_CTRL |',
    '                    r::B_AX_GNT_WL_TX_SW_VAL | r::B_AX_GNT_WL_TX_SW_CTRL |',
    '                    r::B_AX_GNT_BT_RX_SW_CTRL | r::B_AX_GNT_BT_TX_SW_CTRL);',
    '    }',
    '  }',
])
if BT_MARKER in htext:
    print('HalKestrel.cpp: 8852BE BT coex already patched')
else:
    for what, old in (('pcie_deinit', DEINIT_OLD), ('coex_mac_init', COEX_OLD)):
        if htext.count(old) != 1:
            sys.exit(f'HalKestrel.cpp: {what} moved; update patch-radio-rtl.py')
    htext = htext.replace(DEINIT_OLD, DEINIT_NEW).replace(COEX_OLD, COEX_NEW)
    hal.write_text(htext, encoding='utf-8')
    print('HalKestrel.cpp: kept on-die Bluetooth alive on RTL8852BE PCIe')

# Allow passing active AWDL peer MAC to set_station_identity and re-arming BA CAM
# across concurrent channel switches on RTL8852BE.
PEER_ACK_MARKER = 'nekodrop (8852BE peer ACK + concurrent BA)'
hal_h = pathlib.Path(sys.argv[1]) / 'upstream' / 'devourer' / 'src' / 'kestrel' / 'HalKestrel.h'
hhtext = hal_h.read_text(encoding='utf-8')
HAL_H_OLD = NL.join([
    '  bool set_station_identity(const uint8_t own[6], const uint8_t bssid[6]);',
    '  /* Back to `inject_sa` with no link, sniffer mode and the Bluetooth wait. */',
    '  bool clear_station_identity(const uint8_t inject_sa[6]);',
    '  /* After set_station_identity: names `peer` in the address CAM entry of',
    '   * macid 0 and opens a BA CAM entry for its A-MPDUs on `tid`. */',
    '  bool accept_block_ack(const uint8_t own[6], const uint8_t bssid[6],',
    '                        const uint8_t peer[6], uint8_t tid, uint16_t ssn,',
    '                        uint16_t buffer_size);',
    '  bool end_block_ack();',
])
HAL_H_NEW = NL.join([
    '  /* ' + PEER_ACK_MARKER + ' */',
    '  bool set_station_identity(const uint8_t own[6], const uint8_t bssid[6],',
    '                            const uint8_t *peer = nullptr);',
    '  /* Back to `inject_sa` with no link, sniffer mode and the Bluetooth wait. */',
    '  bool clear_station_identity(const uint8_t inject_sa[6]);',
    '  /* After set_station_identity: names `peer` in the address CAM entry of',
    '   * macid 0 and opens a BA CAM entry for its A-MPDUs on `tid`. */',
    '  bool accept_block_ack(const uint8_t own[6], const uint8_t bssid[6],',
    '                        const uint8_t peer[6], uint8_t tid, uint16_t ssn,',
    '                        uint16_t buffer_size);',
    '  bool set_block_ack_cam(uint8_t tid, uint16_t ssn, uint16_t buffer_size);',
    '  bool end_block_ack();',
])
if PEER_ACK_MARKER in hhtext:
    print('HalKestrel.h: peer ACK + concurrent BA already patched')
else:
    if hhtext.count(HAL_H_OLD) != 1:
        sys.exit('HalKestrel.h: set_station_identity moved; update patch-radio-rtl.py')
    hal_h.write_text(hhtext.replace(HAL_H_OLD, HAL_H_NEW), encoding='utf-8')
    print('HalKestrel.h: added optional peer TMA + set_block_ack_cam')

htext = hal.read_text(encoding='utf-8')
HAL_CPP_OLD = NL.join([
    'bool HalKestrel::set_station_identity(const uint8_t own[6],',
    '                                      const uint8_t bssid[6]) {',
    '  namespace r = kestrel::reg;',
    '  /* A station answers on its primary 20 MHz: only then does the width of a',
    '   * wider channel matter to the MAC. */',
    '  if (_cur_width_mhz != 20)',
    '    set_channel_mac(_cur_width_mhz);',
    '  const bool ok = _fw.fw_upd_addr_cam(/*macid=*/0, own, r::MAC_AX_NET_TYPE_ADHOC,',
    '                                      /*addr_cam_idx=*/0, /*bssid_cam_idx=*/0,',
    '                                      bssid);',
])
HAL_CPP_NEW = NL.join([
    '/* ' + PEER_ACK_MARKER + ' */',
    'bool HalKestrel::set_station_identity(const uint8_t own[6],',
    '                                      const uint8_t bssid[6],',
    '                                      const uint8_t *peer) {',
    '  namespace r = kestrel::reg;',
    '  /* A station answers on its primary 20 MHz: only then does the width of a',
    '   * wider channel matter to the MAC. */',
    '  if (_cur_width_mhz != 20)',
    '    set_channel_mac(_cur_width_mhz);',
    '  const bool ok = _fw.fw_upd_addr_cam(/*macid=*/0, own, r::MAC_AX_NET_TYPE_ADHOC,',
    '                                      /*addr_cam_idx=*/0, /*bssid_cam_idx=*/0,',
    '                                      bssid, peer);',
])
BA_CPP_OLD = NL.join([
    'bool HalKestrel::end_block_ack() {',
    '  return _fw.fw_ba_cam(/*macid=*/0, 0, 0, 0, /*entry_idx=*/0, /*valid=*/false);',
    '}',
])
BA_CPP_NEW = NL.join([
    'bool HalKestrel::set_block_ack_cam(uint8_t tid, uint16_t ssn,',
    '                                   uint16_t buffer_size) {',
    '  return _fw.fw_ba_cam(/*macid=*/0, tid, ssn, buffer_size, /*entry_idx=*/0,',
    '                       /*valid=*/true);',
    '}',
    '',
    'bool HalKestrel::end_block_ack() {',
    '  return _fw.fw_ba_cam(/*macid=*/0, 0, 0, 0, /*entry_idx=*/0, /*valid=*/false);',
    '}',
])
if PEER_ACK_MARKER in htext:
    print('HalKestrel.cpp: peer ACK + concurrent BA already patched')
else:
    for what, old in (('set_station_identity', HAL_CPP_OLD), ('end_block_ack', BA_CPP_OLD)):
        if htext.count(old) != 1:
            sys.exit(f'HalKestrel.cpp: {what} moved; update patch-radio-rtl.py')
    htext = htext.replace(HAL_CPP_OLD, HAL_CPP_NEW).replace(BA_CPP_OLD, BA_CPP_NEW)
    hal.write_text(htext, encoding='utf-8')
    print('HalKestrel.cpp: wired peer TMA + set_block_ack_cam')
