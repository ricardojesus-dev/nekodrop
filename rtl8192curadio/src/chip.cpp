// SPDX-License-Identifier: GPL-2.0-only
/* See chip.h. Register names, values and order are the Linux driver's; the
 * comments say what a step is for where that driver knows it. */
#include "chip.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define BIT(n) (1u << (n))
#include "rtl8xxxu_regs.h"
#include "tables.h"

namespace rtl8192cu {
namespace {

constexpr unsigned kMaxPolls = 500;
constexpr unsigned kFirmwarePolls = 1000;
constexpr size_t kFirmwareHeaderBytes = 32;
constexpr size_t kFirmwarePageBytes = 4096;
constexpr size_t kFirmwareBlockBytes = 128;
constexpr uint8_t kMaxTxPower = 0x3f;
/* Transmit buffer pages of 128 bytes, and how many each queue is sure of. */
constexpr uint8_t kTxPages = 0xf8;
constexpr uint8_t kPagesHigh = 0x0c, kPagesLow = 0x02, kPagesNormal = 0x02;
constexpr uint16_t kRxBoundary = 0x27ff;
constexpr unsigned kRfA = 0, kRfB = 1;

struct RfPathRegs {
  uint16_t hssi1, hssi2, lssi, pi_read, si_read, sw_ctrl, int_oe;
};
constexpr RfPathRegs kRfPath[2] = {
    {REG_FPGA0_XA_HSSI_PARM1, REG_FPGA0_XA_HSSI_PARM2, REG_FPGA0_XA_LSSI_PARM,
     REG_HSPI_XA_READBACK, REG_FPGA0_XA_LSSI_READBACK, REG_FPGA0_XA_RF_SW_CTRL,
     REG_FPGA0_XA_RF_INT_OE},
    {REG_FPGA0_XB_HSSI_PARM1, REG_FPGA0_XB_HSSI_PARM2, REG_FPGA0_XB_LSSI_PARM,
     REG_HSPI_XB_READBACK, REG_FPGA0_XB_LSSI_READBACK, REG_FPGA0_XB_RF_SW_CTRL,
     REG_FPGA0_XB_RF_INT_OE},
};

/* What is added to each rate's transmit power, by register. */
struct PowerBase {
  uint32_t a_ofdm18_06, a_ofdm54_24, a_mcs3_0, a_mcs7_4, a_mcs11_8, a_mcs15_12;
  uint32_t b_ofdm18_06, b_ofdm54_24, b_mcs3_0, b_mcs7_4, b_mcs11_8, b_mcs15_12;
};
constexpr PowerBase kPowerBase = {
    0x07090c0c, 0x01020405, 0x0b0c0c0e, 0x01030506, 0x0b0c0d0e, 0x01030509,
    0x07090c0c, 0x01020405, 0x0b0c0d0e, 0x01030509, 0x0b0c0d0e, 0x01030509};
constexpr PowerBase kPowerBaseHighPower = {
    0x06080808, 0x00040406, 0x04060608, 0x00020204, 0x04060608, 0x00020204,
    0x06080808, 0x00040406, 0x04060608, 0x00020204, 0x04060608, 0x00020204};

constexpr uint16_t kAddaRegs[16] = {
    REG_FPGA0_XCD_SWITCH_CTRL, REG_BLUETOOTH,    REG_RX_WAIT_CCA,
    REG_TX_CCK_RFON,           REG_TX_CCK_BBON,  REG_TX_OFDM_RFON,
    REG_TX_OFDM_BBON,          REG_TX_TO_RX,     REG_TX_TO_TX,
    REG_RX_CCK,                REG_RX_OFDM,      REG_RX_WAIT_RIFS,
    REG_RX_TO_RX,              REG_STANDBY,      REG_SLEEP,
    REG_PMPD_ANAEN};
constexpr uint16_t kIqkMacRegs[4] = {REG_TXPAUSE, REG_BEACON_CTRL,
                                     REG_BEACON_CTRL_1, REG_GPIO_MUXCFG};
constexpr uint16_t kIqkBbRegs[9] = {
    REG_OFDM0_TRX_PATH_ENABLE, REG_OFDM0_TR_MUX_PAR, REG_FPGA0_XCD_RF_SW_CTRL,
    REG_CONFIG_ANT_A,          REG_CONFIG_ANT_B,     REG_FPGA0_XAB_RF_SW_CTRL,
    REG_FPGA0_XA_RF_INT_OE,    REG_FPGA0_XB_RF_INT_OE, REG_FPGA0_RF_MODE};

std::string text(const char *format, unsigned a = 0, unsigned b = 0,
                 unsigned c = 0) {
  char line[200];
  std::snprintf(line, sizeof(line), format, a, b, c);
  return line;
}

unsigned channel_group(uint8_t channel) {
  return channel < 4 ? 0 : channel < 10 ? 1 : 2;
}

int8_t low_nibble(uint8_t value) {
  return static_cast<int8_t>(static_cast<int8_t>(value << 4) >> 4);
}
int8_t high_nibble(uint8_t value) {
  return static_cast<int8_t>(static_cast<int8_t>(value) >> 4);
}

} // namespace

/* ---------------------------------------------------------- registers */

uint8_t Chip::read8(uint16_t address) {
  uint8_t value = 0;
  _bus.read(address, {&value, 1});
  return value;
}
uint16_t Chip::read16(uint16_t address) {
  uint8_t b[2]{};
  _bus.read(address, b);
  return static_cast<uint16_t>(b[0] | b[1] << 8);
}
uint32_t Chip::read32(uint16_t address) {
  uint8_t b[4]{};
  _bus.read(address, b);
  return b[0] | b[1] << 8 | b[2] << 16 | static_cast<uint32_t>(b[3]) << 24;
}
void Chip::write8(uint16_t address, uint8_t value) {
  _bus.write(address, {&value, 1});
}
void Chip::write16(uint16_t address, uint16_t value) {
  const uint8_t b[2] = {static_cast<uint8_t>(value),
                        static_cast<uint8_t>(value >> 8)};
  _bus.write(address, b);
}
void Chip::write32(uint16_t address, uint32_t value) {
  const uint8_t b[4] = {
      static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8),
      static_cast<uint8_t>(value >> 16), static_cast<uint8_t>(value >> 24)};
  _bus.write(address, b);
}

uint32_t Chip::read_rf(unsigned path, uint8_t reg) {
  const RfPathRegs &rf = kRfPath[path];
  uint32_t hssia = read32(REG_FPGA0_XA_HSSI_PARM2);
  uint32_t value = path == kRfA ? hssia : read32(rf.hssi2);
  value &= ~FPGA0_HSSI_PARM2_ADDR_MASK;
  value |= static_cast<uint32_t>(reg) << FPGA0_HSSI_PARM2_ADDR_SHIFT;
  value |= FPGA0_HSSI_PARM2_EDGE_READ;
  hssia &= ~FPGA0_HSSI_PARM2_EDGE_READ;
  write32(REG_FPGA0_XA_HSSI_PARM2, hssia);
  _bus.wait_us(10);
  write32(rf.hssi2, value);
  _bus.wait_us(100);
  hssia |= FPGA0_HSSI_PARM2_EDGE_READ;
  write32(REG_FPGA0_XA_HSSI_PARM2, hssia);
  _bus.wait_us(10);
  const bool pi = (read32(rf.hssi1) & FPGA0_HSSI_PARM1_PI) != 0;
  return read32(pi ? rf.pi_read : rf.si_read) & 0xfffff;
}

void Chip::write_rf(unsigned path, uint8_t reg, uint32_t value) {
  write32(kRfPath[path].lssi,
          static_cast<uint32_t>(reg) << FPGA0_LSSI_PARM_ADDR_SHIFT |
              (value & FPGA0_LSSI_PARM_DATA_MASK));
  _bus.wait_us(1);
}

/* ------------------------------------------------------ identification */

const ChipInfo &Chip::identify() {
  const uint32_t config = read32(REG_SYS_CFG);
  if (config == 0 || config == 0xffffffff)
    throw ChipError(text("the chip does not answer (configuration %08x)", config));
  if (config & SYS_CFG_TRP_VAUX_EN)
    throw ChipError("this is an engineering sample, which is not supported");
  _info = {};
  _info.cut = static_cast<uint8_t>((config & SYS_CFG_CHIP_VERSION_MASK) >> 12);
  _info.umc = (config & SYS_CFG_VENDOR_ID) != 0;
  if (config & SYS_CFG_TYPE_ID) {
    const uint32_t bonding = read32(REG_HPON_FSM) & HPON_FSM_BONDING_MASK;
    const bool one_transmitter = bonding == HPON_FSM_BONDING_1T2R;
    _info.name = one_transmitter ? "RTL8191CU" : "RTL8192CU";
    _info.tx_paths = one_transmitter ? 1 : 2;
    _info.rf_paths = _info.rx_paths = 2;
  } else {
    _info.name = "RTL8188CU";
  }

  const uint16_t endpoints = read16(REG_NORMAL_SIE_EP_TX);
  _info.queue_high = (endpoints & NORMAL_SIE_EP_TX_HIGH_MASK) != 0;
  _info.queue_normal = (endpoints & NORMAL_SIE_EP_TX_NORMAL_MASK) != 0;
  _info.queue_low = (endpoints & NORMAL_SIE_EP_TX_LOW_MASK) != 0;
  if (!_info.queue_high && !_info.queue_normal && !_info.queue_low) {
    /* Not every device says so there; then their number tells. */
    _info.queue_high = _bulk_outs >= 1;
    _info.queue_normal = _bulk_outs >= 2;
    _info.queue_low = _bulk_outs >= 3;
  }

  read_efuse();
  parse_efuse();
  return _info;
}

uint8_t Chip::read_efuse8(uint16_t offset) {
  write8(REG_EFUSE_CTRL + 1, static_cast<uint8_t>(offset));
  uint8_t high = read8(REG_EFUSE_CTRL + 2);
  high = static_cast<uint8_t>((high & 0xfc) | ((offset >> 8) & 0x03));
  write8(REG_EFUSE_CTRL + 2, high);
  write8(REG_EFUSE_CTRL + 3, read8(REG_EFUSE_CTRL + 3) & 0x7f);
  for (unsigned i = 0; i < kMaxPolls; i++) {
    if (!(read32(REG_EFUSE_CTRL) & BIT(31))) continue;
    _bus.wait_us(50);
    return static_cast<uint8_t>(read32(REG_EFUSE_CTRL));
  }
  throw ChipError("the calibration memory cannot be read");
}

/* The memory holds sections of four words, each with a header that says
 * which section it is and which of its words follow. */
void Chip::read_efuse() {
  constexpr uint16_t kContentBytes = 512;
  write8(REG_EFUSE_ACCESS, EFUSE_ACCESS_ENABLE);
  const uint16_t isolation = read16(REG_SYS_ISO_CTRL);
  if (!(isolation & SYS_ISO_PWC_EV12V))
    write16(REG_SYS_ISO_CTRL, isolation | SYS_ISO_PWC_EV12V);
  const uint16_t function = read16(REG_SYS_FUNC);
  if (!(function & SYS_FUNC_ELDR))
    write16(REG_SYS_FUNC, function | SYS_FUNC_ELDR);
  const uint16_t clock = read16(REG_SYS_CLKR);
  if (!(clock & SYS_CLK_LOADER_ENABLE) || !(clock & SYS_CLK_ANA8M))
    write16(REG_SYS_CLKR, clock | SYS_CLK_LOADER_ENABLE | SYS_CLK_ANA8M);

  _efuse.fill(0xff);
  uint16_t at = 0;
  while (at < kContentBytes) {
    const uint8_t header = read_efuse8(at++);
    if (header == 0xff) break;
    unsigned section, disabled;
    if ((header & 0x1f) == 0x0f) {
      const uint8_t extended = read_efuse8(at++);
      if ((extended & 0x0f) == 0x0f) continue;
      section = ((header & 0xe0) >> 5) | ((extended & 0xf0) >> 1);
      disabled = extended & 0x0f;
    } else {
      section = header >> 4;
      disabled = header & 0x0f;
    }
    size_t to = section * 8;
    for (unsigned word = 0; word < 4; word++, to += 2) {
      if (disabled & BIT(word)) continue;
      if (to + 1 >= _efuse.size())
        throw ChipError("the calibration memory is damaged");
      _efuse[to] = read_efuse8(at++);
      _efuse[to + 1] = read_efuse8(at++);
    }
  }
  write8(REG_EFUSE_ACCESS, EFUSE_ACCESS_DISABLE);
}

void Chip::parse_efuse() {
  if (_efuse[0] != 0x29 || _efuse[1] != 0x81)
    throw ChipError(text("the calibration memory is not this chip's (%02x%02x)",
                         _efuse[1], _efuse[0]));
  std::copy_n(_efuse.begin() + 0x16, 6, _info.address.begin());
  for (unsigned group = 0; group < 3; group++) {
    for (unsigned path = 0; path < 2; path++) {
      _power[path].cck[group] = _efuse[0x5a + 3 * path + group];
      _power[path].ht40[group] = _efuse[0x60 + 3 * path + group];
    }
    const auto split = [&](size_t at, auto member) {
      (_power[kRfA].*member)[group] = low_nibble(_efuse[at + group]);
      (_power[kRfB].*member)[group] = high_nibble(_efuse[at + group]);
    };
    split(0x66, &TxPower::ht40_2s_diff);
    split(0x69, &TxPower::ht20_diff);
    split(0x6c, &TxPower::ofdm_diff);
  }
  if (_efuse[0x79] & 0x20) {
    _info.name = "RTL8188RU";
    _info.high_power = true;
  }
}

Chip::FirmwareKind Chip::firmware_kind() const {
  if (!_info.umc) return FirmwareKind::Tsmc;
  if (_info.cut || _info.tx_paths == 2) return FirmwareKind::UmcB;
  return FirmwareKind::UmcA;
}

/* -------------------------------------------------------------- power */

void Chip::power_on() {
  unsigned i;
  for (i = 100; i; i--)
    if (read8(REG_APS_FSMCO) & APS_FSMCO_PFM_ALDN) break;
  if (!i) throw ChipError("the chip's power is not ready");

  write8(REG_RSV_CTRL, 0x0);
  write8(REG_SPS0_CTRL, 0x2b);
  _bus.wait_us(100);

  const uint8_t ldo = read8(REG_LDOV12D_CTRL);
  if (!(ldo & LDOV12D_ENABLE)) {
    write8(REG_LDOV12D_CTRL, ldo | LDOV12D_ENABLE);
    _bus.wait_us(100);
    write8(REG_SYS_ISO_CTRL,
           static_cast<uint8_t>(read8(REG_SYS_ISO_CTRL) & ~SYS_ISO_MD2PP));
  }

  write16(REG_APS_FSMCO, read16(REG_APS_FSMCO) | APS_FSMCO_MAC_ENABLE);
  for (i = 1000; i; i--)
    if (!(read16(REG_APS_FSMCO) & APS_FSMCO_MAC_ENABLE)) break;
  if (!i) throw ChipError("the chip's MAC does not switch on");

  write16(REG_APS_FSMCO, APS_FSMCO_HW_SUSPEND | APS_FSMCO_ENABLE_POWERDOWN |
                             APS_FSMCO_PFM_ALDN);
  write16(REG_SYS_ISO_CTRL,
          static_cast<uint16_t>(read16(REG_SYS_ISO_CTRL) & ~SYS_ISO_DIOR));

  write8(REG_APSD_CTRL,
         static_cast<uint8_t>(read8(REG_APSD_CTRL) & ~APSD_CTRL_OFF));
  for (i = 200; i; i--)
    if (!(read8(REG_APSD_CTRL) & APSD_CTRL_OFF_STATUS)) break;
  if (!i) throw ChipError("the chip does not leave its power saving");

  write16(REG_CR, read16(REG_CR) | CR_HCI_TXDMA_ENABLE | CR_HCI_RXDMA_ENABLE |
                      CR_TXDMA_ENABLE | CR_RXDMA_ENABLE | CR_PROTOCOL_ENABLE |
                      CR_SCHEDULE_ENABLE | CR_MAC_TX_ENABLE | CR_MAC_RX_ENABLE);
  write8(0xfe10, 0x19);

  if (_info.high_power)
    write32(REG_FPGA0_XCD_RF_PARM, read32(REG_FPGA0_XCD_RF_PARM) & ~BIT(1));
}

void Chip::power_off() {
  if (_info.high_power)
    write32(REG_FPGA0_XCD_RF_PARM, read32(REG_FPGA0_XCD_RF_PARM) | BIT(1));

  /* Let what is under way end. */
  write8(REG_TXPAUSE, 0xff);
  write32(REG_RXPKT_NUM, read32(REG_RXPKT_NUM) | RXPKT_NUM_RW_RELEASE_EN);
  for (unsigned i = 0; i < 100; i++)
    if (read32(REG_RXPKT_NUM) & RXPKT_NUM_RXDMA_IDLE) break;
  write16(REG_RQPN_NPQ, 0);
  write32(REG_RQPN, 0x80000000);
  _bus.wait_us(2000);

  /* Active to low power. */
  for (unsigned i = 0; i < kMaxPolls && read32(0x5f8); i++) _bus.wait_us(10);
  write8(REG_SYS_FUNC,
         static_cast<uint8_t>(read8(REG_SYS_FUNC) & ~SYS_FUNC_BBRSTB));
  _bus.wait_us(2);
  write8(REG_SYS_FUNC,
         static_cast<uint8_t>(read8(REG_SYS_FUNC) & ~SYS_FUNC_BB_GLB_RSTN));
  write8(REG_CR, CR_HCI_TXDMA_ENABLE | CR_HCI_RXDMA_ENABLE);
  write8(REG_CR + 1, static_cast<uint8_t>(read8(REG_CR + 1) & ~BIT(1)));
  write8(REG_DUAL_TSF_RST, read8(REG_DUAL_TSF_RST) | DUAL_TSF_TX_OK);

  write8(REG_RF_CTRL, 0x00);
  /* The firmware is stopped by holding its processor in reset. */
  write16(REG_SYS_FUNC,
          static_cast<uint16_t>(read16(REG_SYS_FUNC) & ~SYS_FUNC_CPU_ENABLE));
  write8(REG_MCU_FW_DL, 0x00);

  /* To the state the card emulation starts from. */
  write8(REG_LEDCFG2,
         static_cast<uint8_t>(read8(REG_LEDCFG2) & ~LEDCFG2_DPDT_SELECT));
  write8(REG_APS_FSMCO + 1, read8(REG_APS_FSMCO + 1) | BIT(1));
  unsigned i;
  for (i = kMaxPolls; i; i--) {
    if (!(read8(REG_APS_FSMCO + 1) & BIT(1))) break;
    _bus.wait_us(10);
  }
  if (!i) _log("the chip's MAC does not switch off");
  write8(REG_SYS_ISO_CTRL, read8(REG_SYS_ISO_CTRL) | SYS_ISO_ANALOG_IPS);
  write8(REG_LDOA15_CTRL,
         static_cast<uint8_t>(read8(REG_LDOA15_CTRL) & ~LDOA15_ENABLE));

  /* And off. */
  write8(REG_APS_FSMCO + 3, 0x20);
  uint8_t state = read8(REG_APS_FSMCO + 1);
  state = static_cast<uint8_t>((state & ~BIT(4)) | BIT(3));
  write8(REG_APS_FSMCO + 1, state);
  write8(REG_APS_FSMCO + 1, read8(REG_APS_FSMCO + 1) | BIT(7));
  write8(REG_GPIO_INTM + 2, read8(REG_GPIO_INTM + 2) | BIT(0));

  const uint8_t reserved = read8(REG_RSV_CTRL + 1);
  write8(REG_RSV_CTRL + 1, static_cast<uint8_t>(reserved & ~BIT(0)));
  write8(REG_RSV_CTRL + 1, reserved | BIT(0));
  write8(REG_RSV_CTRL, 0x0e);
}

/* ----------------------------------------------- queues and firmware */

void Chip::reserve_queue_pages() {
  const uint32_t high = _info.queue_high ? kPagesHigh : 0;
  const uint32_t low = _info.queue_low ? kPagesLow : 0;
  const uint32_t normal = _info.queue_normal ? kPagesNormal : 0;
  write32(REG_RQPN_NPQ, normal << RQPN_NPQ_SHIFT);
  const uint32_t shared = kTxPages - high - low - normal - 1;
  write32(REG_RQPN, RQPN_LOAD | high << RQPN_HI_PQ_SHIFT |
                        low << RQPN_LO_PQ_SHIFT | shared << RQPN_PUB_PQ_SHIFT);
}

void Chip::map_queues() {
  const unsigned count = _info.queue_high + _info.queue_normal + _info.queue_low;
  uint16_t fast, middle, slow;
  if (count == 3) {
    fast = TRXDMA_QUEUE_HIGH;
    middle = TRXDMA_QUEUE_NORMAL;
    slow = TRXDMA_QUEUE_LOW;
    _management_endpoint = 0;
    _data_endpoint = 2;
  } else if (count == 2) {
    fast = _info.queue_high ? TRXDMA_QUEUE_HIGH : TRXDMA_QUEUE_NORMAL;
    slow = _info.queue_low ? TRXDMA_QUEUE_LOW : TRXDMA_QUEUE_NORMAL;
    middle = fast;
    _management_endpoint = 0;
    _data_endpoint = 1;
  } else {
    fast = middle = slow = _info.queue_high  ? TRXDMA_QUEUE_HIGH
                           : _info.queue_low ? TRXDMA_QUEUE_LOW
                                             : TRXDMA_QUEUE_NORMAL;
    _management_endpoint = _data_endpoint = 0;
  }
  uint16_t map = read16(REG_TRXDMA_CTRL) & 0x7;
  map |= fast << TRXDMA_CTRL_VOQ_SHIFT | middle << TRXDMA_CTRL_VIQ_SHIFT |
         slow << TRXDMA_CTRL_BEQ_SHIFT | slow << TRXDMA_CTRL_BKQ_SHIFT |
         fast << TRXDMA_CTRL_MGQ_SHIFT |
         static_cast<uint16_t>(fast << TRXDMA_CTRL_HIQ_SHIFT);
  write16(REG_TRXDMA_CTRL, map);
}

unsigned Chip::endpoint_index(Queue queue) const {
  const unsigned index =
      queue == Queue::Management ? _management_endpoint : _data_endpoint;
  return _bulk_outs ? (std::min)(index, _bulk_outs - 1) : 0;
}

void Chip::reset_8051() {
  write8(REG_RSV_CTRL + 1,
         static_cast<uint8_t>(read8(REG_RSV_CTRL + 1) & ~BIT(0)));
  uint16_t function = read16(REG_SYS_FUNC);
  function = static_cast<uint16_t>(function & ~SYS_FUNC_CPU_ENABLE);
  write16(REG_SYS_FUNC, function);
  write8(REG_RSV_CTRL + 1, read8(REG_RSV_CTRL + 1) | BIT(0));
  write16(REG_SYS_FUNC, function | SYS_FUNC_CPU_ENABLE);
}

void Chip::load_firmware(std::span<const uint8_t> file) {
  if (file.size() <= kFirmwareHeaderBytes || file.size() > 32 * 1024)
    throw ChipError("the firmware file has the wrong size");
  const unsigned signature = file[0] | file[1] << 8;
  if ((signature & 0xfff0) != 0x88c0 && (signature & 0xfff0) != 0x92c0)
    throw ChipError(text("the firmware is not for this chip (%04x)", signature));
  const auto code = file.subspan(kFirmwareHeaderBytes);

  write8(REG_SYS_FUNC + 1, read8(REG_SYS_FUNC + 1) | 4);
  write16(REG_SYS_FUNC, read16(REG_SYS_FUNC) | SYS_FUNC_CPU_ENABLE);
  if (read8(REG_MCU_FW_DL) & MCU_FW_RAM_SEL) {
    write8(REG_MCU_FW_DL, 0x00);
    reset_8051();
  }
  write8(REG_MCU_FW_DL, read8(REG_MCU_FW_DL) | MCU_FW_DL_ENABLE);
  write32(REG_MCU_FW_DL, read32(REG_MCU_FW_DL) & ~BIT(19));
  write8(REG_MCU_FW_DL, read8(REG_MCU_FW_DL) | MCU_FW_DL_CSUM_REPORT);

  for (size_t at = 0; at < code.size(); at += kFirmwarePageBytes) {
    const uint8_t page = static_cast<uint8_t>(at / kFirmwarePageBytes);
    write8(REG_MCU_FW_DL + 2,
           static_cast<uint8_t>((read8(REG_MCU_FW_DL + 2) & 0xf8) | page));
    const size_t bytes = (std::min)(kFirmwarePageBytes, code.size() - at);
    for (size_t sent = 0; sent < bytes; sent += kFirmwareBlockBytes)
      _bus.write(static_cast<uint16_t>(REG_FW_START_ADDRESS + sent),
                 code.subspan(at + sent,
                              (std::min)(kFirmwareBlockBytes, bytes - sent)));
  }
  write16(REG_MCU_FW_DL,
          static_cast<uint16_t>(read16(REG_MCU_FW_DL) & ~MCU_FW_DL_ENABLE));

  unsigned i;
  for (i = 0; i < kFirmwarePolls; i++)
    if (read32(REG_MCU_FW_DL) & MCU_FW_DL_CSUM_REPORT) break;
  if (i == kFirmwarePolls)
    throw ChipError("the chip did not take the firmware");
  uint32_t state = read32(REG_MCU_FW_DL);
  state |= MCU_FW_DL_READY;
  state &= ~MCU_WINT_INIT_READY;
  write32(REG_MCU_FW_DL, state);
  reset_8051();
  for (i = 0; i < kFirmwarePolls; i++) {
    if (read32(REG_MCU_FW_DL) & MCU_WINT_INIT_READY) break;
    _bus.wait_us(100);
  }
  if (i == kFirmwarePolls) throw ChipError("the firmware did not start");
  _log(text("firmware %u.%u is running", file[4] | file[5] << 8, file[6]));
}

/* --------------------------------------------------- MAC, BB and RF */

void Chip::init_mac() {
  for (const auto &[reg, val] : tables::kMac) {
    if (reg == 0xffff) break;
    write8(reg, val);
  }
  write8(REG_MAX_AGGR_NUM, 0x0a);
}

void Chip::init_baseband() {
  const auto load = [this](std::span<const tables::Reg32> table) {
    for (const auto &[reg, val] : table) {
      if (reg == 0xffff) break;
      write32(reg, val);
      _bus.wait_us(1);
    }
  };
  write8(REG_AFE_PLL_CTRL, read8(REG_AFE_PLL_CTRL) | AFE_PLL_320_ENABLE);
  _bus.wait_us(2);
  write8(REG_AFE_PLL_CTRL + 1, 0xff);
  _bus.wait_us(2);
  write16(REG_SYS_FUNC,
          read16(REG_SYS_FUNC) | SYS_FUNC_BB_GLB_RSTN | SYS_FUNC_BBRSTB);
  write32(REG_AFE_XTAL_CTRL, read32(REG_AFE_XTAL_CTRL) & ~AFE_XTAL_RF_GATE);
  write8(REG_RF_CTRL, RF_ENABLE | RF_RSTB | RF_SDMRSTB);

  if (_info.high_power)
    load(tables::kPhy1THighPower);
  else if (_info.tx_paths == 2)
    load(tables::kPhy2T);
  else
    load(tables::kPhy1T);
  if (_info.high_power && _info.umc && _info.cut == 1)
    write8(REG_OFDM0_AGC_PARM1 + 2, 0x50);
  if (_info.high_power)
    load(tables::kAgcHighPower);
  else
    load(tables::kAgc);

  const uint32_t ldoa15 = LDOA15_ENABLE | LDOA15_OBUF;
  const uint32_t ldov12d = LDOV12D_ENABLE | BIT(2) | (2 << LDOV12D_VADJ_SHIFT);
  write32(REG_LDOA15_CTRL, 1u << 24 | 0x57u << 16 | ldov12d << 8 | ldoa15);

  if (_info.tx_paths == 1 && _info.rx_paths == 2) {
    /* Boards with one transmitter and two receivers send on path B. */
    const auto change = [this](uint16_t reg, uint32_t clear, uint32_t set) {
      write32(reg, (read32(reg) & ~clear) | set);
    };
    change(REG_FPGA0_TX_INFO, BIT(0) | BIT(1), BIT(1));
    change(REG_FPGA1_TX_INFO, 0x300033, 0x200022);
    change(REG_CCK0_AFE_SETTING, CCK0_AFE_RX_MASK | 0xff000000,
           0x40000000 | CCK0_AFE_RX_ANT_B);
    change(REG_OFDM0_TRX_PATH_ENABLE, OFDM_RF_PATH_RX_MASK | OFDM_RF_PATH_TX_MASK,
           OFDM_RF_PATH_RX_A | OFDM_RF_PATH_RX_B | OFDM_RF_PATH_TX_B);
    change(REG_OFDM0_AGC_PARM1, BIT(4) | BIT(5), BIT(4));
    for (const uint16_t reg : {REG_TX_CCK_RFON, REG_TX_CCK_BBON, REG_TX_OFDM_RFON,
                               REG_TX_OFDM_BBON, REG_TX_TO_TX})
      change(reg, BIT(27) | BIT(26), BIT(27));
  }
}

void Chip::init_rf_path(unsigned path) {
  const RfPathRegs &rf = kRfPath[path];
  const uint16_t environment = read16(rf.sw_ctrl) & FPGA0_RF_RFENV;
  write32(rf.int_oe, read32(rf.int_oe) | BIT(20));
  _bus.wait_us(1);
  write32(rf.int_oe, read32(rf.int_oe) | BIT(4));
  _bus.wait_us(1);
  write32(rf.hssi2, read32(rf.hssi2) & ~FPGA0_HSSI_3WIRE_ADDR_LEN);
  _bus.wait_us(1);
  write32(rf.hssi2, read32(rf.hssi2) & ~FPGA0_HSSI_3WIRE_DATA_LEN);
  _bus.wait_us(1);

  const std::span<const tables::RfReg> table =
      path == kRfB            ? std::span<const tables::RfReg>(tables::kRadioB2T)
      : _info.high_power      ? std::span<const tables::RfReg>(tables::kRadioA1THighPower)
      : _info.rf_paths == 1   ? std::span<const tables::RfReg>(tables::kRadioA1T)
                              : std::span<const tables::RfReg>(tables::kRadioA2T);
  for (const auto &[reg, val] : table) {
    if (reg == 0xff) break;
    switch (reg) { /* not registers: how long to wait */
    case 0xfe: _bus.wait_us(50000); continue;
    case 0xfd: _bus.wait_us(5000); continue;
    case 0xfc: _bus.wait_us(1000); continue;
    case 0xfb: _bus.wait_us(50); continue;
    case 0xfa: _bus.wait_us(5); continue;
    case 0xf9: _bus.wait_us(1); continue;
    default: break;
    }
    write_rf(path, reg, val);
    _bus.wait_us(1);
  }
  write16(rf.sw_ctrl, static_cast<uint16_t>(
                          (read16(rf.sw_ctrl) & ~FPGA0_RF_RFENV) | environment));
}

void Chip::init_rf() {
  init_rf_path(kRfA);
  if (_info.rf_paths == 2) init_rf_path(kRfB);
}

void Chip::write_llt(uint8_t address, uint8_t data) {
  write32(REG_LLT_INIT, LLT_OP_WRITE | static_cast<uint32_t>(address) << 8 | data);
  for (unsigned i = 0; i < 20; i++)
    if ((read32(REG_LLT_INIT) & LLT_OP_MASK) == LLT_OP_INACTIVE) return;
  throw ChipError("the chip's packet memory cannot be set up");
}

/* Links the packet memory's pages: the transmit pages in a chain, the rest in
 * a ring. */
void Chip::init_llt() {
  for (unsigned page = 0; page < kTxPages; page++)
    write_llt(static_cast<uint8_t>(page), static_cast<uint8_t>(page + 1));
  write_llt(kTxPages, 0xff);
  for (unsigned page = kTxPages + 1; page < 255; page++)
    write_llt(static_cast<uint8_t>(page), static_cast<uint8_t>(page + 1));
  write_llt(255, kTxPages + 1);
}

void Chip::usb_quirks() {
  const auto phy = [this](uint8_t a, uint8_t b) {
    write8(0xfe40, a);
    write8(0xfe41, b);
    write8(0xfe42, 0x80);
  };
  phy(0xe0, 0x8d);
  write32(REG_TXDMA_OFFSET_CHK, 0xfd0320);
  if (!_info.cut && _info.umc) return;
  phy(0xe6, 0x94);
  phy(0xe0, 0x19);
  phy(0xe5, 0x91);
  phy(0xe2, 0x81);
}

/* ---------------------------------------------------------- tx power */

void Chip::set_tx_power(uint8_t channel) {
  const unsigned group = channel_group(channel);
  const PowerBase &base = _info.high_power ? kPowerBaseHighPower : kPowerBase;
  const auto four = [](int value) {
    return static_cast<uint32_t>(value & 0xff) * 0x01010101u;
  };
  uint32_t cck[2], ofdm[2], mcs[2];
  for (unsigned path = 0; path < 2; path++) {
    const TxPower &power = _power[path];
    uint8_t level = power.cck[group];
    if (_info.high_power) level = (std::min)(level, uint8_t{0x20});
    cck[path] = (std::min)(level, kMaxTxPower);
    ofdm[path] = four(power.ht40[group] + power.ofdm_diff[group]);
    mcs[path] = four(power.ht40[group] + power.ht20_diff[group]);
  }

  write32(REG_TX_AGC_A_CCK1_MCS32,
          (read32(REG_TX_AGC_A_CCK1_MCS32) & 0xffff00ff) | cck[0] << 8);
  write32(REG_TX_AGC_B_CCK11_A_CCK2_11,
          cck[0] << 8 | cck[0] << 16 | cck[0] << 24 | cck[1]);
  write32(REG_TX_AGC_B_CCK1_55_MCS32,
          (read32(REG_TX_AGC_B_CCK1_55_MCS32) & 0xff) | cck[1] << 8 |
              cck[1] << 16 | cck[1] << 24);

  write32(REG_TX_AGC_A_RATE18_06, ofdm[0] + base.a_ofdm18_06);
  write32(REG_TX_AGC_B_RATE18_06, ofdm[1] + base.b_ofdm18_06);
  write32(REG_TX_AGC_A_RATE54_24, ofdm[0] + base.a_ofdm54_24);
  write32(REG_TX_AGC_B_RATE54_24, ofdm[1] + base.b_ofdm54_24);
  write32(REG_TX_AGC_A_MCS03_MCS00, mcs[0] + base.a_mcs3_0);
  write32(REG_TX_AGC_B_MCS03_MCS00, mcs[1] + base.b_mcs3_0);
  write32(REG_TX_AGC_A_MCS07_MCS04, mcs[0] + base.a_mcs7_4);
  write32(REG_TX_AGC_B_MCS07_MCS04, mcs[1] + base.b_mcs7_4);
  write32(REG_TX_AGC_A_MCS11_MCS08, mcs[0] + base.a_mcs11_8);
  write32(REG_TX_AGC_B_MCS11_MCS08, mcs[1] + base.b_mcs11_8);

  const auto last = [this](uint16_t reg, uint32_t value, uint16_t imbalance) {
    write32(reg, value);
    int level = static_cast<int>(value >> 24);
    for (unsigned i = 0; i < 3; i++) {
      level = (std::max)(level - (i != 2 ? 8 : 6), 0);
      write8(static_cast<uint16_t>(imbalance + i), static_cast<uint8_t>(level));
    }
  };
  last(REG_TX_AGC_A_MCS15_MCS12, mcs[0] + base.a_mcs15_12,
       REG_OFDM0_XC_TX_IQ_IMBALANCE);
  last(REG_TX_AGC_B_MCS15_MCS12, mcs[1] + base.b_mcs15_12,
       REG_OFDM0_XD_TX_IQ_IMBALANCE);
}

/* ------------------------------------------------------- calibration */

void Chip::calibrate_lc() {
  const uint32_t lstf = read32(REG_OFDM1_LSTF);
  const bool continuous = (lstf & OFDM_LSTF_MASK) != 0;
  uint32_t mode[2]{};
  if (continuous) {
    write32(REG_OFDM1_LSTF, lstf & ~OFDM_LSTF_MASK);
    for (unsigned path = 0; path < _info.tx_paths; path++) {
      mode[path] = read_rf(path, RF6052_REG_AC);
      write_rf(path, RF6052_REG_AC, (mode[path] & 0x8ffff) | 0x10000);
    }
  } else {
    write8(REG_TXPAUSE, 0xff);
  }
  write_rf(kRfA, RF6052_REG_MODE_AG, read_rf(kRfA, RF6052_REG_MODE_AG) | 0x08000);
  _bus.wait_us(100000);
  if (continuous) {
    write32(REG_OFDM1_LSTF, lstf);
    for (unsigned path = 0; path < _info.tx_paths; path++)
      write_rf(path, RF6052_REG_AC, mode[path]);
  } else {
    write8(REG_TXPAUSE, 0x00);
  }
}

void Chip::adda_on(bool path_a) {
  uint32_t on = path_a ? 0x04db25a4 : 0x0b1b25a4;
  if (_info.tx_paths == 1) {
    on = 0x0bdb25a0;
    write32(kAddaRegs[0], 0x0b1b25a0);
  } else {
    write32(kAddaRegs[0], on);
  }
  for (size_t i = 1; i < std::size(kAddaRegs); i++) write32(kAddaRegs[i], on);
}

int Chip::iqk_path_a() {
  write32(REG_TX_IQK_TONE_A, 0x10008c1f);
  write32(REG_RX_IQK_TONE_A, 0x10008c1f);
  write32(REG_TX_IQK_PI_A, 0x82140102);
  write32(REG_RX_IQK_PI_A, _info.rf_paths > 1 ? 0x28160202 : 0x28160502);
  if (_info.rf_paths > 1) {
    write32(REG_TX_IQK_TONE_B, 0x10008c22);
    write32(REG_RX_IQK_TONE_B, 0x10008c22);
    write32(REG_TX_IQK_PI_B, 0x82140102);
    write32(REG_RX_IQK_PI_B, 0x28160202);
  }
  write32(REG_IQK_AGC_RSP, 0x001028d1);
  write32(REG_IQK_AGC_PTS, 0xf9000000);
  write32(REG_IQK_AGC_PTS, 0xf8000000);
  _bus.wait_us(1000);

  const uint32_t eac = read32(REG_RX_POWER_AFTER_IQK_A_2);
  const uint32_t e94 = read32(REG_TX_POWER_BEFORE_IQK_A);
  const uint32_t e9c = read32(REG_TX_POWER_AFTER_IQK_A);
  const uint32_t ea4 = read32(REG_RX_POWER_BEFORE_IQK_A_2);
  if ((eac & BIT(28)) || (e94 & 0x03ff0000) == 0x01420000 ||
      (e9c & 0x03ff0000) == 0x00420000)
    return 0;
  if ((eac & BIT(27)) || (ea4 & 0x03ff0000) == 0x01320000 ||
      (eac & 0x03ff0000) == 0x00360000)
    return 1;
  return 3;
}

int Chip::iqk_path_b() {
  write32(REG_IQK_AGC_CONT, 0x00000002);
  write32(REG_IQK_AGC_CONT, 0x00000000);
  _bus.wait_us(1000);

  const uint32_t eac = read32(REG_RX_POWER_AFTER_IQK_A_2);
  const uint32_t eb4 = read32(REG_TX_POWER_BEFORE_IQK_B);
  const uint32_t ebc = read32(REG_TX_POWER_AFTER_IQK_B);
  const uint32_t ec4 = read32(REG_RX_POWER_BEFORE_IQK_B_2);
  const uint32_t ecc = read32(REG_RX_POWER_AFTER_IQK_B_2);
  if ((eac & BIT(31)) || (eb4 & 0x03ff0000) == 0x01420000 ||
      (ebc & 0x03ff0000) == 0x00420000)
    return 0;
  if ((eac & BIT(30)) || (ec4 & 0x03ff0000) == 0x01320000 ||
      (ecc & 0x03ff0000) == 0x00360000)
    return 1;
  return 3;
}

void Chip::calibrate_iq_round(IqResults &result, int round) {
  constexpr int kTries = 2;
  const bool two = _info.tx_paths > 1;
  if (round == 0) {
    for (size_t i = 0; i < std::size(kAddaRegs); i++)
      _adda_backup[i] = read32(kAddaRegs[i]);
    for (size_t i = 0; i < 3; i++) _mac_backup[i] = read8(kIqkMacRegs[i]);
    _mac_backup[3] = read32(kIqkMacRegs[3]);
    for (size_t i = 0; i < std::size(kIqkBbRegs); i++)
      _bb_backup[i] = read32(kIqkBbRegs[i]);
  }
  adda_on(true);
  if (round == 0)
    _pi_mode = (read32(REG_FPGA0_XA_HSSI_PARM1) & FPGA0_HSSI_PARM1_PI) != 0;
  if (!_pi_mode) {
    write32(REG_FPGA0_XA_HSSI_PARM1, 0x01000100);
    write32(REG_FPGA0_XB_HSSI_PARM1, 0x01000100);
  }
  write32(REG_FPGA0_RF_MODE, read32(REG_FPGA0_RF_MODE) & ~FPGA_RF_MODE_CCK);
  write32(REG_OFDM0_TRX_PATH_ENABLE, 0x03a05600);
  write32(REG_OFDM0_TR_MUX_PAR, 0x000800e4);
  write32(REG_FPGA0_XCD_RF_SW_CTRL, 0x22204000);
  if (!_info.high_power)
    write32(REG_FPGA0_XAB_RF_SW_CTRL,
            read32(REG_FPGA0_XAB_RF_SW_CTRL) | FPGA0_RF_PAPE |
                FPGA0_RF_PAPE << FPGA0_RF_BD_CTRL_SHIFT);
  write32(REG_FPGA0_XA_RF_INT_OE, read32(REG_FPGA0_XA_RF_INT_OE) & ~BIT(10));
  write32(REG_FPGA0_XB_RF_INT_OE, read32(REG_FPGA0_XB_RF_INT_OE) & ~BIT(10));
  if (two) {
    write32(REG_FPGA0_XA_LSSI_PARM, 0x00010000);
    write32(REG_FPGA0_XB_LSSI_PARM, 0x00010000);
  }

  write8(kIqkMacRegs[0], 0x3f);
  for (size_t i = 1; i < 3; i++)
    write8(kIqkMacRegs[i], static_cast<uint8_t>(_mac_backup[i] & ~BIT(3)));
  write8(kIqkMacRegs[3], static_cast<uint8_t>(_mac_backup[3] & ~BIT(5)));

  write32(REG_CONFIG_ANT_A, 0x00080000);
  if (two) write32(REG_CONFIG_ANT_B, 0x00080000);
  write32(REG_FPGA0_IQK, 0x80800000);
  write32(REG_TX_IQK, 0x01007c00);
  write32(REG_RX_IQK, 0x01004800);

  const auto measured = [this](uint16_t reg) {
    return static_cast<int>(read32(reg) >> 16 & 0x3ff);
  };
  for (int i = 0; i < kTries; i++) {
    const int ok = iqk_path_a();
    if (ok == 3 || (i == kTries - 1 && ok == 1)) {
      result[round][0] = measured(REG_TX_POWER_BEFORE_IQK_A);
      result[round][1] = measured(REG_TX_POWER_AFTER_IQK_A);
    }
    if (ok == 3) {
      result[round][2] = measured(REG_RX_POWER_BEFORE_IQK_A_2);
      result[round][3] = measured(REG_RX_POWER_AFTER_IQK_A_2);
      break;
    }
  }
  if (two) {
    write32(REG_FPGA0_IQK, 0x0);
    write32(REG_FPGA0_XA_LSSI_PARM, 0x00010000);
    write32(REG_FPGA0_IQK, 0x80800000);
    adda_on(false);
    for (int i = 0; i < kTries; i++) {
      const int ok = iqk_path_b();
      if (ok == 3 || (i == kTries - 1 && ok == 1)) {
        result[round][4] = measured(REG_TX_POWER_BEFORE_IQK_B);
        result[round][5] = measured(REG_TX_POWER_AFTER_IQK_B);
      }
      if (ok == 3) {
        result[round][6] = measured(REG_RX_POWER_BEFORE_IQK_B_2);
        result[round][7] = measured(REG_RX_POWER_AFTER_IQK_B_2);
        break;
      }
    }
  }
  write32(REG_FPGA0_IQK, 0);
  if (!round) return;

  if (!_pi_mode) {
    write32(REG_FPGA0_XA_HSSI_PARM1, 0x01000000);
    write32(REG_FPGA0_XB_HSSI_PARM1, 0x01000000);
  }
  for (size_t i = 0; i < std::size(kAddaRegs); i++)
    write32(kAddaRegs[i], _adda_backup[i]);
  for (size_t i = 0; i < 3; i++)
    write8(kIqkMacRegs[i], static_cast<uint8_t>(_mac_backup[i]));
  write32(kIqkMacRegs[3], _mac_backup[3]);
  for (size_t i = 0; i < std::size(kIqkBbRegs); i++)
    write32(kIqkBbRegs[i], _bb_backup[i]);
  write32(REG_FPGA0_XA_LSSI_PARM, 0x00032ed3);
  if (two) write32(REG_FPGA0_XB_LSSI_PARM, 0x00032ed3);
  write32(REG_TX_IQK_TONE_A, 0x01008c00);
  write32(REG_RX_IQK_TONE_A, 0x01008c00);
}

/* Whether two rounds agree. Where only one path does, its values are kept in
 * the fourth row. */
bool Chip::similar(IqResults &result, int first, int second) const {
  constexpr int kTolerance = 5;
  const unsigned bound = _info.tx_paths > 1 ? 8 : 4;
  int candidate[2] = {-1, -1};
  unsigned different = 0;
  for (unsigned i = 0; i < bound; i++) {
    if (std::abs(result[first][i] - result[second][i]) <= kTolerance) continue;
    if ((i == 2 || i == 6) && !different) {
      if (result[first][i] + result[first][i + 1] == 0)
        candidate[i / 4] = second;
      else if (result[second][i] + result[second][i + 1] == 0)
        candidate[i / 4] = first;
      else
        different |= 1u << i;
    } else {
      different |= 1u << i;
    }
  }
  if (!different) {
    bool same = true;
    for (unsigned path = 0; path < bound / 4; path++) {
      if (candidate[path] < 0) continue;
      for (unsigned i = path * 4; i < (path + 1) * 4 - 2; i++)
        result[3][i] = result[candidate[path]][i];
      same = false;
    }
    return same;
  }
  if (!(different & 0x0f))
    std::copy_n(result[first], 4, result[3]);
  else if (!(different & 0xf0) && _info.tx_paths > 1)
    std::copy_n(result[first] + 4, 4, result[3] + 4);
  return false;
}

void Chip::apply_iq(IqResults &result, int candidate, unsigned path,
                    bool tx_only) {
  const bool a = path == kRfA;
  const int *values = result[candidate] + (a ? 0 : 4);
  const uint16_t tx = a ? REG_OFDM0_XA_TX_IQ_IMBALANCE : REG_OFDM0_XB_TX_IQ_IMBALANCE;
  const uint16_t rx = a ? REG_OFDM0_XA_RX_IQ_IMBALANCE : REG_OFDM0_XB_RX_IQ_IMBALANCE;
  const uint16_t afe = a ? REG_OFDM0_XC_TX_AFE : REG_OFDM0_XD_TX_AFE;
  const uint32_t x_bit = a ? BIT(31) : BIT(27), y_bit = a ? BIT(29) : BIT(25);
  const auto change = [this](uint16_t reg, uint32_t clear, uint32_t set) {
    write32(reg, (read32(reg) & ~clear) | set);
  };
  const auto extended = [](int value) {
    return value & 0x200 ? static_cast<int>(static_cast<uint32_t>(value) | 0xfffffc00u)
                         : value;
  };
  const int old = static_cast<int>(read32(tx) >> 22);

  const int x = extended(values[0]);
  change(tx, 0x3ff, static_cast<uint32_t>(x * old >> 8) & 0x3ff);
  change(REG_OFDM0_ENERGY_CCA_THRES, x_bit, (x * old >> 7) & 1 ? x_bit : 0);
  const int y = extended(values[1]);
  const uint32_t c = static_cast<uint32_t>(y * old >> 8);
  change(afe, 0xf0000000, ((c & 0x3c0) >> 6) << 28);
  change(tx, 0x003f0000, (c & 0x3f) << 16);
  change(REG_OFDM0_ENERGY_CCA_THRES, y_bit, (y * old >> 7) & 1 ? y_bit : 0);
  if (tx_only) return;

  change(rx, 0x3ff, static_cast<uint32_t>(values[2]) & 0x3ff);
  change(rx, 0xfc00, (static_cast<uint32_t>(values[3]) & 0x3f) << 10);
  const uint32_t rest = static_cast<uint32_t>(values[3]) >> 6 & 0xf;
  if (a)
    change(REG_OFDM0_RX_IQ_EXT_ANTA, 0xf0000000, rest << 28);
  else
    change(REG_OFDM0_AGC_RSSI_TABLE, 0x0000f000, rest << 12);
}

void Chip::calibrate_iq() {
  IqResults result{};
  int candidate = -1;
  read32(REG_FPGA0_RF_MODE);
  calibrate_iq_round(result, 0);
  calibrate_iq_round(result, 1);
  if (similar(result, 0, 1)) {
    candidate = 0;
  } else {
    calibrate_iq_round(result, 2);
    if (similar(result, 0, 2)) {
      candidate = 0;
    } else if (similar(result, 1, 2)) {
      candidate = 1;
    } else {
      int sum = 0;
      for (const int value : result[3]) sum += value;
      if (sum) candidate = 3;
    }
  }
  if (candidate < 0) {
    _log("the IQ calibration did not settle; going on without it");
    return;
  }
  const int *best = result[candidate];
  if (best[0]) apply_iq(result, candidate, kRfA, best[2] == 0);
  if (_info.tx_paths > 1 && best[4])
    apply_iq(result, candidate, kRfB, best[6] == 0);
}

/* --------------------------------------------------- start and stop */

void Chip::enable_rf() {
  write8(REG_SPS0_CTRL, read8(REG_SPS0_CTRL) | BIT(0) | BIT(3));
  uint32_t value = read32(REG_FPGA0_XAB_RF_PARM);
  value = (value & ~(BIT(4) | BIT(5))) | BIT(3);
  if (_info.rf_paths == 2) value = (value & ~(BIT(20) | BIT(21))) | BIT(19);
  write32(REG_FPGA0_XAB_RF_PARM, value);

  value = read32(REG_OFDM0_TRX_PATH_ENABLE) & ~OFDM_RF_PATH_TX_MASK;
  if (_info.tx_paths == 2)
    value |= OFDM_RF_PATH_TX_A | OFDM_RF_PATH_TX_B;
  else if (_info.rf_paths == 2)
    value |= OFDM_RF_PATH_TX_B;
  else
    value |= OFDM_RF_PATH_TX_A;
  write32(REG_OFDM0_TRX_PATH_ENABLE, value);

  write32(REG_FPGA0_RF_MODE, read32(REG_FPGA0_RF_MODE) & ~FPGA_RF_MODE_JAPAN);
  write32(REG_RX_WAIT_CCA, _info.rf_paths == 2 ? 0x63db25a0 : 0x631b25a0);
  for (unsigned path = 0; path < _info.rf_paths; path++)
    write_rf(path, RF6052_REG_AC, 0x32d95);
  write8(REG_TXPAUSE, 0x00);
}

void Chip::disable_rf() {
  const uint8_t sps0 = read8(REG_SPS0_CTRL);
  uint32_t value = read32(REG_FPGA0_XAB_RF_PARM);
  value &= ~(BIT(3) | BIT(4) | BIT(5));
  if (_info.rf_paths == 2) value &= ~(BIT(19) | BIT(20) | BIT(21));
  write32(REG_FPGA0_XAB_RF_PARM, value);
  write32(REG_OFDM0_TRX_PATH_ENABLE,
          read32(REG_OFDM0_TRX_PATH_ENABLE) & ~OFDM_RF_PATH_TX_MASK);
  write32(REG_FPGA0_RF_MODE, read32(REG_FPGA0_RF_MODE) | FPGA_RF_MODE_JAPAN);
  write32(REG_RX_WAIT_CCA, _info.rf_paths == 2 ? 0x00db25a0 : 0x001b25a0);
  for (unsigned path = 0; path < _info.rf_paths; path++)
    write_rf(path, RF6052_REG_AC, 0);
  write8(REG_SPS0_CTRL, static_cast<uint8_t>(sps0 & ~(BIT(0) | BIT(3))));
}

void Chip::start(uint8_t channel, std::span<const uint8_t> firmware) {
  /* A chip that something else left running starts over from off, so that
   * every start is the same. */
  const uint8_t control = read8(REG_CR);
  if (control != 0xea && (read16(REG_SYS_CLKR) & SYS_CLK_MAC_CLK_ENABLE)) {
    _log("the chip was left running; switching it off first");
    power_off();
    /* From off to where power_on() starts. */
    write8(REG_RSV_CTRL, 0x0);
    write8(REG_APS_FSMCO + 1, static_cast<uint8_t>(read8(REG_APS_FSMCO + 1) &
                                                   ~(BIT(3) | BIT(7))));
    write8(REG_GPIO_INTM + 2,
           static_cast<uint8_t>(read8(REG_GPIO_INTM + 2) & ~BIT(0)));
    write8(REG_APS_FSMCO + 1, static_cast<uint8_t>(read8(REG_APS_FSMCO + 1) &
                                                   ~(BIT(3) | BIT(4))));
    _bus.wait_us(10000);
  }

  power_on();
  _started = true;
  reserve_queue_pages();
  map_queues();
  write16(REG_TRXFF_BNDY + 2, kRxBoundary);
  load_firmware(firmware);
  init_mac();
  init_baseband();
  init_rf();

  write32(REG_FPGA0_TX_INFO, 0x00000003);
  uint32_t value = FPGA0_RF_TRSW | FPGA0_RF_TRSWB | FPGA0_RF_ANTSW |
                   FPGA0_RF_ANTSWB |
                   (FPGA0_RF_ANTSW | FPGA0_RF_ANTSWB) << FPGA0_RF_BD_CTRL_SHIFT;
  if (!_info.high_power)
    value |= FPGA0_RF_PAPE | FPGA0_RF_PAPE << FPGA0_RF_BD_CTRL_SHIFT;
  write32(REG_FPGA0_XAB_RF_SW_CTRL, value);
  write32(REG_FPGA0_XA_RF_INT_OE, 0x66f60210);

  constexpr uint8_t kBoundary = kTxPages + 1;
  write8(REG_TXPKTBUF_BCNQ_BDNY, kBoundary);
  write8(REG_TXPKTBUF_MGQ_BDNY, kBoundary);
  write8(REG_TXPKTBUF_WMAC_LBK_BF_HD, kBoundary);
  write8(REG_TRXFF_BNDY, kBoundary);
  write8(REG_TDECTRL + 1, kBoundary);
  write8(REG_PBP, PBP_PAGE_SIZE_128 << PBP_PAGE_SIZE_RX_SHIFT |
                      PBP_PAGE_SIZE_128 << PBP_PAGE_SIZE_TX_SHIFT);
  init_llt();
  usb_quirks();

  write8(REG_RX_DRVINFO_SZ, 4); /* signal strength, in units of 8 bytes */
  write32(REG_HISR, 0xffffffff);
  write32(REG_HIMR, 0xffffffff);

  _receive_filter = RCR_ACCEPT_PHYS_MATCH | RCR_ACCEPT_MCAST | RCR_ACCEPT_BCAST |
                    RCR_ACCEPT_MGMT_FRAME | RCR_HTC_LOC_CTRL |
                    RCR_APPEND_PHYSTAT | RCR_APPEND_ICV | RCR_APPEND_MIC |
                    RCR_ACCEPT_AP;
  write32(REG_RCR, _receive_filter);
  write32(REG_MAR, 0xffffffff);
  write32(REG_MAR + 4, 0xffffffff);

  value = read32(REG_RESPONSE_RATE_SET) & ~uint32_t{RESPONSE_RATE_BITMAP_ALL};
  write32(REG_RESPONSE_RATE_SET, value | RESPONSE_RATE_RRSR_INIT_2G);
  write8(REG_INIRTS_RATE_SEL, 8);

  write16(REG_SPEC_SIFS, 0x100a);
  write16(REG_RETRY_LIMIT, 0x3030);
  write16(REG_MAC_SPEC_SIFS, 0x100a);
  write16(REG_SIFS_CCK, 0x100a);
  write16(REG_SIFS_OFDM, 0x100a);
  write32(REG_EDCA_BE_PARAM, 0x005ea42b);
  write32(REG_EDCA_BK_PARAM, 0x0000a44f);
  write32(REG_EDCA_VI_PARAM, 0x005ea324);
  write32(REG_EDCA_VO_PARAM, 0x002fa226);
  /* After how many repeats a frame goes at the next lower rate. */
  write32(REG_DARFRC, 0x00000000);
  write32(REG_DARFRC + 4, 0x10080404);
  write32(REG_RARFRC, 0x04030201);
  write32(REG_RARFRC + 4, 0x08070605);
  write8(REG_FWHW_TXQ_CTRL, read8(REG_FWHW_TXQ_CTRL) | FWHW_TXQ_CTRL_AMPDU_RETRY);
  write8(REG_ACKTO, 0x40);

  write16(REG_BEACON_CTRL,
          BEACON_DISABLE_TSF_UPDATE | BEACON_DISABLE_TSF_UPDATE << 8);
  write16(REG_TBTT_PROHIBIT, 0x6404);
  write8(REG_DRIVER_EARLY_INT, DRIVER_EARLY_INT_TIME);
  write8(REG_BEACON_DMA_TIME, BEACON_DMA_ATIME_INT_TIME);
  write16(REG_BEACON_TCFG, 0x660F);

  /* One frame per USB transfer: the client times what it hears. */
  write8(REG_USB_SPECIAL_OPTION, static_cast<uint8_t>(read8(REG_USB_SPECIAL_OPTION) &
                                                      ~USB_SPEC_USB_AGG_ENABLE));
  write8(REG_TRXDMA_CTRL, static_cast<uint8_t>(read8(REG_TRXDMA_CTRL) &
                                               ~TRXDMA_CTRL_RXDMA_AGG_EN));

  write32(REG_FPGA0_RF_MODE,
          read32(REG_FPGA0_RF_MODE) | FPGA_RF_MODE_CCK | FPGA_RF_MODE_OFDM);
  write32(REG_CAM_CMD, CAM_CMD_POLLING | BIT(30));
  set_tx_power(channel);
  if (_info.tx_paths != 2)
    write8(REG_LEDCFG2, read8(REG_LEDCFG2) | LEDCFG2_DPDT_SELECT);
  write8(REG_HWSEQ_CTRL, 0xff);
  write32(REG_BAR_MODE_CTRL, 0x0201ffff);
  write16(REG_FAST_EDCA_CTRL, 0);

  calibrate_lc();
  calibrate_iq();
  write_rf(kRfA, RF6052_REG_T_METER, 0x60);
  write8(REG_NAV_UPPER, (30000 + NAV_UPPER_UNIT - 1) / NAV_UPPER_UNIT);
  write32(REG_FWHW_TXQ_CTRL,
          read32(REG_FWHW_TXQ_CTRL) | FWHW_TXQ_CTRL_XMIT_MGMT_ACK);

  enable_rf();
  write16(REG_RXFLTMAP2, 0xffff);
  /* Of the control frames, block-ack requests. */
  write16(REG_RXFLTMAP1, 0x0100);
  write16(REG_RXFLTMAP0, 0xffff);
  set_gain(0x1e);
  set_channel(channel);
}

void Chip::stop() {
  if (!_started) return;
  _started = false;
  write8(REG_TXPAUSE, 0xff);
  write16(REG_RXFLTMAP0, 0x0000);
  write16(REG_RXFLTMAP1, 0x0000);
  write16(REG_RXFLTMAP2, 0x0000);
  disable_rf();
  power_off();
}

/* ------------------------------------------------------------ in use */

void Chip::set_channel(uint8_t channel) {
  if (channel < 1 || channel > 14)
    throw ChipError(text("channel %u is not in the 2.4 GHz band", channel));
  set_tx_power(channel);
  write8(REG_BW_OPMODE, read8(REG_BW_OPMODE) | BW_OPMODE_20MHZ);
  write32(REG_FPGA0_RF_MODE, read32(REG_FPGA0_RF_MODE) & ~FPGA_RF_MODE);
  write32(REG_FPGA1_RF_MODE, read32(REG_FPGA1_RF_MODE) & ~FPGA_RF_MODE);
  write32(REG_FPGA0_ANALOG2, read32(REG_FPGA0_ANALOG2) | FPGA0_ANALOG2_20MHZ);
  for (unsigned path = 0; path < _info.rf_paths; path++) {
    const uint32_t mode = read_rf(path, RF6052_REG_MODE_AG);
    write_rf(path, RF6052_REG_MODE_AG,
             (mode & ~uint32_t{MODE_AG_CHANNEL_MASK}) | channel);
  }
  write8(REG_SIFS_CCK + 1, 0x0e);
  write8(REG_SIFS_OFDM + 1, 0x0e);
  write16(REG_R2T_SIFS, 0x0808);
  write16(REG_T2T_SIFS, 0x0a0a);
  for (unsigned path = 0; path < _info.rf_paths; path++)
    write_rf(path, RF6052_REG_MODE_AG,
             read_rf(path, RF6052_REG_MODE_AG) | MODE_AG_CHANNEL_20MHZ);
}

void Chip::set_identity(const Mac &own, const Mac &bssid) {
  /* Bytes, as the Linux driver writes them: wider writes there fail. */
  for (size_t i = 0; i < own.size(); i++)
    write8(static_cast<uint16_t>(REG_MACID + i), own[i]);
  for (size_t i = 0; i < bssid.size(); i++)
    write8(static_cast<uint16_t>(REG_BSSID + i), bssid[i]);
  /* AWDL frames name no access point, as in an ad-hoc network. */
  write8(REG_MSR, static_cast<uint8_t>((read8(REG_MSR) & 0x0c) | MSR_LINKTYPE_ADHOC));
}

void Chip::set_promiscuous(bool on) {
  _receive_filter = on ? _receive_filter | RCR_ACCEPT_AP
                       : _receive_filter & ~RCR_ACCEPT_AP;
  write32(REG_RCR, _receive_filter);
}

void Chip::receive_acknowledgements() { write16(REG_RXFLTMAP1, 0x2100); }

void Chip::set_gain(uint8_t gain) {
  for (const uint16_t reg : {REG_OFDM0_XA_AGC_CORE1, REG_OFDM0_XB_AGC_CORE1})
    write32(reg, (read32(reg) & ~uint32_t{OFDM0_X_AGC_CORE1_IGI_MASK}) | gain);
}

} // namespace rtl8192cu
