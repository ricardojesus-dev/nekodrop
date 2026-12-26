# Runs a Wi-Fi station beside AWDL on the RTL8822CE (Concurrent mode).
# Usage: python patch-radio-c822-station.py <winawdl folder>
#
# devourer gets a second station identity (the MAC's port 1), so the card
# acknowledges the router's frames as well as AWDL's. winawdl's radio starts
# nekodrop's rtlradio/ beside its relay and shares the card with it under one
# lock. Every other Realtek card takes the same path as before.
#
# Runs last: it edits files all the other radio patches touch. Idempotent;
# exits with an error when the source no longer matches.
import pathlib
import shutil
import sys

repo = pathlib.Path(__file__).resolve().parent.parent
root = pathlib.Path(sys.argv[1])
dev = root / 'upstream' / 'devourer' / 'src'
MARKER = 'nekodrop (RTL8822CE station)'


def patch(path, edits):
    text = path.read_text(encoding='utf-8')
    if MARKER in text:
        print(f'{path.name}: already patched')
        return
    for what, old, new in edits:
        if text.count(old) != 1:
            sys.exit(f'{path.name}: {what} found {text.count(old)} times, not once')
        text = text.replace(old, new)
    if MARKER not in text:
        sys.exit(f'{path.name}: the patch leaves no marker')
    path.write_text(text, encoding='utf-8')
    print(f'{path.name}: patched')


shutil.copyfile(repo / 'rtlradio' / 'devourer' / 'StationPort1.h', dev / 'StationPort1.h')

patch(dev / 'IRadio.h', [
    ('the station identity', '''  virtual bool ClearStationIdentity() { return true; }
''', '''  virtual bool ClearStationIdentity() { return true; }

  /* nekodrop (RTL8822CE station): a second address the MAC acknowledges for,
   * beside SetStationIdentity's. False: the backend has none. */
  virtual bool SetSecondStationIdentity(const devourer::MacAddr &own,
                                        const devourer::MacAddr &bssid) {
    (void)own;
    (void)bssid;
    return false;
  }
  virtual bool ClearSecondStationIdentity() { return true; }
'''),
])

patch(dev / 'jaguar3' / 'RtlJaguar3Device.h', [
    ('the StationArm include', '#include "StationArm.h"\n',
     '#include "StationArm.h"\n#include "StationPort1.h" /* nekodrop (RTL8822CE station) */\n'),
    ('the identity overrides', '''  bool ClearStationIdentity() override;
''', '''  bool ClearStationIdentity() override;
  bool SetSecondStationIdentity(const devourer::MacAddr &own,
                                const devourer::MacAddr &bssid) override;
  bool ClearSecondStationIdentity() override;
'''),
    ('the StationArm member', '''  devourer::StationArm _station; /* under _reg_mu */
''', '''  devourer::StationArm _station; /* under _reg_mu */
  devourer::StationPort1 _station1; /* under _reg_mu */
'''),
])

jag = dev / 'jaguar3' / 'RtlJaguar3Device.cpp'
text = jag.read_text(encoding='utf-8')
if MARKER not in text:
    clear = '''    if (_station.armed())
      (void)_station.clear(_device, _logger, "Jaguar3");
'''
    if text.count(clear) != 2:
        sys.exit(f'{jag.name}: {text.count(clear)} teardown paths, not 2')
    text = text.replace(clear, clear + '''    (void)_station1.clear(_device, _logger);
''')
    anchor = 'void RtlJaguar3Device::ClearAckResponder() {\n'
    if text.count(anchor) != 1:
        sys.exit(f'{jag.name}: ClearAckResponder moved')
    text = text.replace(anchor, '''/* nekodrop (RTL8822CE station) */
bool RtlJaguar3Device::SetSecondStationIdentity(
    const devourer::MacAddr &own, const devourer::MacAddr &bssid) {
  std::lock_guard<std::mutex> lk(_reg_mu);
  if (!_station_ready || _variant != jaguar3::ChipVariant::C8822C)
    return false;
  return _station1.arm(_device, own, bssid, _logger);
}

bool RtlJaguar3Device::ClearSecondStationIdentity() {
  std::lock_guard<std::mutex> lk(_reg_mu);
  return _station1.clear(_device, _logger);
}

''' + anchor)
    jag.write_text(text, encoding='utf-8')
    print(f'{jag.name}: patched')
else:
    print(f'{jag.name}: already patched')

patch(root / 'radio' / 'winawdl_radio.cpp', [
    ('the includes', '#include "reorder_buffer.h"\n',
     '#include "reorder_buffer.h"\n#include "rtl_concurrent.h" /* nekodrop (RTL8822CE station) */\n'),
    ('serve_client', '''                  Session &session, FrameCapture *capture, uint8_t channel,
                  Logger_t logger) {
''', '''                  Session &session, FrameCapture *capture, uint8_t channel,
                  Logger_t logger, std::mutex &card_use,
                  RtlConcurrent *beside) {
'''),
    ('the doorbell', '''  const auto tell_card = [&] {
''', '''  const auto tell_card = [&] {
    const std::lock_guard<std::mutex> using_card(card_use);
'''),
    ('the client message', '''    if (header.length && !pipe.read_exact(payload.data(), header.length)) break;
''', '''    if (header.length && !pipe.read_exact(payload.data(), header.length)) break;

    /* The card may be on the router's channel; it can move until it is ours. */
    const bool to_air = beside && header.type == RADIO_LINK_TX;
    if (to_air && !beside->may_send(payload)) continue;
    const std::lock_guard<std::mutex> using_card(card_use);
    if (to_air && beside->away()) continue;
'''),
    ('the options', '''  std::string usb_id; /* nekodrop (USB): vid:pid, empty = PCIe */
''', '''  std::string usb_id; /* nekodrop (USB): vid:pid, empty = PCIe */
  std::string sta_config; /* the Wi-Fi network to join beside AWDL */
'''),
    ('the option parser', '''    else if (argument == "--usb" && i + 1 < argc)
''', '''    else if (argument == "--sta-config" && i + 1 < argc)
      options.sta_config = argv[++i];
    else if (argument == "--usb" && i + 1 < argc)
'''),
    ('the usage text', '"[--no-quick-submit] [--usb vid:pid]\\n",',
     '"[--no-quick-submit] [--usb vid:pid] [--sta-config file]\\n",'),
    ('the receive thread', '''  std::thread receiver([&] {
    std::vector<uint8_t> message;
    radio->StartRxLoop([&](const Packet &packet) {
''', '''  std::mutex card_use; /* the relay and the station both send */
  std::unique_ptr<RtlConcurrent> beside;
  if (card && radio->GetAdapterCaps().chip_id == 0x13) {
    beside = std::make_unique<RtlConcurrent>(
        *radio, card_use, logger,
        RtlConcurrent::Options{.sta_config = options->sta_config,
                               .channel = channel,
                               .width_mhz = options->width_mhz,
                               .tell_card = [&card] { card->tx_kick(); },
                               .quit = [] { g_devourer_should_stop = true; }});
  } else if (!options->sta_config.empty()) {
    discard_station_config(options->sta_config);
    logger->warn("radio: event: wifi failed");
  }
  std::thread receiver([&] {
    std::vector<uint8_t> message;
    radio->StartRxLoop([&](const Packet &packet) {
      if (beside) beside->received(packet);
'''),
    ('the serving loop', '''  bool served = false;
  while (!stopping() && !served && pipe.wait_for_client()) {
    if (card) card->set_tx_kick_deferred(options->quick_submit);
    served = serve_client(pipe, *radio, card.get(), session, capture.get(),
                          channel, logger);
    if (card) card->set_tx_kick_deferred(false);
    pipe.drop_client();
  }
''', '''  if (beside) beside->start();
  const auto defer_kick = [&](bool deferred) {
    const std::lock_guard<std::mutex> using_card(card_use);
    if (card) card->set_tx_kick_deferred(deferred);
  };
  bool served = false;
  while (!stopping() && !served && pipe.wait_for_client()) {
    defer_kick(options->quick_submit);
    served = serve_client(pipe, *radio, card.get(), session, capture.get(),
                          channel, logger, card_use, beside.get());
    defer_kick(false);
    pipe.drop_client();
  }
  if (beside) beside->stop();
'''),
])

patch(root / 'radio' / 'CMakeLists.txt', [
    ('the radio program', '''winawdl_radio_program(winawdl_radio winawdl_radio.cpp radio_link.h)
''', '''# nekodrop (RTL8822CE station): the Wi-Fi station beside AWDL.
set(NEKODROP_ROOT "${WINAWDL_ROOT}/../.." CACHE PATH "nekodrop's repository")
add_subdirectory("${NEKODROP_ROOT}/radiocommon" radiocommon)
add_library(rtl_station STATIC "${NEKODROP_ROOT}/rtlradio/src/rtl_station.cpp")
target_compile_features(rtl_station PUBLIC cxx_std_20)
target_include_directories(rtl_station PUBLIC "${NEKODROP_ROOT}/rtlradio/src")
target_compile_options(rtl_station PRIVATE /W4 /WX /utf-8)
target_link_libraries(rtl_station PUBLIC radiocommon_sta)
add_library(rtl_concurrent STATIC "${NEKODROP_ROOT}/rtlradio/src/rtl_concurrent.cpp")
target_compile_features(rtl_concurrent PUBLIC cxx_std_20)
target_compile_definitions(rtl_concurrent PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
    _CRT_SECURE_NO_WARNINGS)
target_compile_options(rtl_concurrent PRIVATE /W4 /utf-8)
target_include_directories(rtl_concurrent INTERFACE "${NEKODROP_ROOT}/rtlradio/src")
target_link_libraries(rtl_concurrent PUBLIC devourer PRIVATE rtl_station winmm)
add_executable(rtl_station_test "${NEKODROP_ROOT}/rtlradio/tests/rtl_station_test.cpp")
target_compile_options(rtl_station_test PRIVATE /W4 /WX /utf-8)
target_link_libraries(rtl_station_test PRIVATE rtl_station)

winawdl_radio_program(winawdl_radio winawdl_radio.cpp radio_link.h)
target_link_libraries(winawdl_radio PRIVATE rtl_concurrent)
'''),
])
