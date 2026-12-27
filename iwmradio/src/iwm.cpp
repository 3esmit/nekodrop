// SPDX-License-Identifier: GPL-2.0-only
// Intel Wireless-AC 9560 (8086:A370) and 9260 (8086:2526), 9000-series bring-up implementation.
#include "iwm.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "awdl_fcs.h"
#include "plat.h"

namespace {

constexpr uint16_t kIntelVendor = 0x8086;
constexpr uint16_t kDev9560 = 0xA370;
constexpr uint16_t kDev9260 = 0x2526;
constexpr uint64_t kDmaCeiling32Bit = 1ULL << 32;
constexpr uint64_t kDmaCeiling36Bit = 1ULL << 36;
constexpr uint32_t kFwChunkMax = 32768; /* 8 contiguous pages (<= 128 KiB FH max) */
constexpr size_t kDmaScanPages = 65536; /* 256 MiB initial scan (fast on 16 GB RAM) */
constexpr size_t kDmaMinPages = 4096;
constexpr int kDmaGrowRounds = 6;
constexpr uint32_t kTxTb0Size = 20;

std::string hex32(uint32_t v) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "0x%08X", v);
  return buf;
}

std::string hex16(uint16_t v) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "0x%04X", v);
  return buf;
}

std::string mac_str(const uint8_t m[6]) {
  char buf[24];
  std::snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x",
                m[0], m[1], m[2], m[3], m[4], m[5]);
  return buf;
}

int primary80_ctrl_pos(uint8_t ch) {
  /* 5 GHz 80 MHz blocks: 36-48, 52-64, 100-112, 116-128, 132-144, 149-161 */
  static constexpr uint8_t kStarts[] = {36, 52, 100, 116, 132, 149};
  for (uint8_t s : kStarts) {
    if (ch == s) return IWM_PHY_VHT_CTRL_POS_2_BELOW;
    if (ch == s + 4) return IWM_PHY_VHT_CTRL_POS_1_BELOW;
    if (ch == s + 8) return IWM_PHY_VHT_CTRL_POS_1_ABOVE;
    if (ch == s + 12) return IWM_PHY_VHT_CTRL_POS_2_ABOVE;
  }
  return -1;
}

int primary40_ctrl_pos(uint8_t ch) {
  if (ch >= 1 && ch <= 7) return IWM_PHY_VHT_CTRL_POS_1_BELOW;
  if (ch >= 8 && ch <= 13) return IWM_PHY_VHT_CTRL_POS_1_ABOVE;
  /* 5 GHz 40 MHz pairs: (36,40), (44,48), (52,56), (60,64),
   * (100,104), (108,112), (116,120), (124,128), (132,136), (140,144),
   * (149,153), (157,161). Channel 165 has no 40 MHz pair. */
  static constexpr uint8_t kPairs[] = {36, 44, 52, 60, 100, 108, 116, 124, 132, 140, 149, 157};
  for (uint8_t s : kPairs) {
    if (ch == s) return IWM_PHY_VHT_CTRL_POS_1_BELOW;
    if (ch == s + 4) return IWM_PHY_VHT_CTRL_POS_1_ABOVE;
  }
  return -1;
}

size_t ieee80211_hdrlen(const uint8_t *frame, size_t len) {
  if (len < 2) return 0;
  const uint8_t fc0 = frame[0];
  const uint8_t fc1 = frame[1];
  const uint8_t type = fc0 & 0x0Cu;
  const uint8_t subtype = (fc0 >> 4) & 0x0Fu;
  if (type == 0x04) { /* Control */
    if (subtype == 0x0C || subtype == 0x0D) return 10; /* CTS/ACK */
    return 16;
  }
  size_t hlen = 24;
  if (type == 0x08) { /* Data */
    if ((fc1 & 0x03) == 0x03) hlen += 6; /* 4-addr */
    if (subtype & 0x08) hlen += 2;       /* QoS */
  }
  if ((fc1 & 0x80) && (type == 0x00 || (type == 0x08 && (subtype & 0x08)))) {
    hlen += 4; /* HT Control (Order bit) */
  }
  return hlen;
}

} // namespace

IwmDevice::IwmDevice(LogFn log_fn, IwmOptions opt)
    : _log(std::move(log_fn)),
      _opt(std::move(opt)),
      _reorder([this](const RxFrame &rf) { deliver_rx_frame(rf); }) {}

IwmDevice::~IwmDevice() { stop(); }

/* ---- Low-level MMIO / PRPH / SRAM helpers ---- */

uint32_t IwmDevice::rd(uint32_t off) {
  const uint64_t t0 = now_us();
  const uint32_t v = _proxy.read32(off);
  _io_rd_us += now_us() - t0;
  _io_rd_n++;
  return v;
}
void IwmDevice::wr(uint32_t off, uint32_t val) {
  const uint64_t t0 = now_us();
  _proxy.write32(off, val);
  _io_wr_us += now_us() - t0;
  _io_wr_n++;
}
void IwmDevice::wr8(uint32_t off, uint8_t val) { _proxy.write8(off, val); }
void IwmDevice::setb(uint32_t off, uint32_t bits) { _proxy.set_bits(off, bits); }
void IwmDevice::clrb(uint32_t off, uint32_t bits) { _proxy.clear_bits(off, bits); }

bool IwmDevice::poll_bit(uint32_t off, uint32_t bits, uint32_t mask, unsigned timeout_us) {
  constexpr unsigned kStepUs = 10;
  for (unsigned t = 0; t <= timeout_us; t += kStepUs) {
    if ((rd(off) & mask) == (bits & mask)) return true;
    delay_us(kStepUs);
  }
  return false;
}

bool IwmDevice::nic_lock() {
  if (_nic_locks > 0) {
    _nic_locks++;
    return true;
  }
  setb(IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
  delay_us(2);
  if (poll_bit(IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_VAL_MAC_ACCESS_EN,
               IWM_CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY |
                   IWM_CSR_GP_CNTRL_REG_FLAG_GOING_TO_SLEEP,
               150000)) {
    _nic_locks++;
    return true;
  }
  _log("ERR: nic_lock failed (CSR_GP_CNTRL=" + hex32(rd(IWM_CSR_GP_CNTRL)) + ")");
  return false;
}

void IwmDevice::nic_unlock() {
  if (_nic_locks > 0 && --_nic_locks == 0) {
    clrb(IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
  }
}

uint32_t IwmDevice::read_prph(uint32_t addr) {
  std::vector<RegOp> ops{
      {IWM_HBUS_TARG_PRPH_RADDR, (addr & 0x000FFFFFu) | (3u << 24), 1},
      {IWM_HBUS_TARG_PRPH_RDAT, 0, 0},
  };
  return _proxy.batch(ops) ? ops[1].value : 0xFFFFFFFFu;
}

void IwmDevice::write_prph(uint32_t addr, uint32_t val) {
  std::vector<RegOp> ops{
      {IWM_HBUS_TARG_PRPH_WADDR, (addr & 0x000FFFFFu) | (3u << 24), 1},
      {IWM_HBUS_TARG_PRPH_WDAT, val, 1},
  };
  _proxy.batch(ops);
}

void IwmDevice::write_prph64(uint32_t addr, uint64_t val) {
  write_prph(addr, static_cast<uint32_t>(val & 0xFFFFFFFFu));
  write_prph(addr + 4, static_cast<uint32_t>(val >> 32));
}

uint32_t IwmDevice::read_prph_unlocked(uint32_t addr) { return read_prph(addr); }
void IwmDevice::write_prph_unlocked(uint32_t addr, uint32_t val) { write_prph(addr, val); }

void IwmDevice::set_bits_prph(uint32_t addr, uint32_t bits) {
  if (nic_lock()) {
    write_prph(addr, read_prph(addr) | bits);
    nic_unlock();
  }
}

void IwmDevice::clear_bits_prph(uint32_t addr, uint32_t bits) {
  if (nic_lock()) {
    write_prph(addr, read_prph(addr) & ~bits);
    nic_unlock();
  }
}

bool IwmDevice::write_mem(uint32_t addr, const uint32_t *vals, unsigned dwords) {
  if (!nic_lock()) return false;
  wr(IWM_HBUS_TARG_MEM_WADDR, addr);
  for (unsigned i = 0; i < dwords; i++) {
    wr(IWM_HBUS_TARG_MEM_WDAT, vals ? vals[i] : 0u);
  }
  nic_unlock();
  return true;
}

bool IwmDevice::read_mem(uint32_t addr, void *out, unsigned dwords) {
  if (!nic_lock()) return false;
  wr(IWM_HBUS_TARG_MEM_RADDR, addr);
  auto *dst = reinterpret_cast<uint32_t *>(out);
  for (unsigned i = 0; i < dwords; i++) {
    dst[i] = rd(IWM_HBUS_TARG_MEM_RDAT);
  }
  nic_unlock();
  return true;
}

/* ---- Hardware Power / Reset / Interrupt Control ---- */

bool IwmDevice::set_hw_ready() {
  setb(IWM_CSR_HW_IF_CONFIG_REG, IWM_CSR_HW_IF_CONFIG_REG_BIT_NIC_READY);
  const bool ready = poll_bit(IWM_CSR_HW_IF_CONFIG_REG,
                              IWM_CSR_HW_IF_CONFIG_REG_BIT_NIC_READY,
                              IWM_CSR_HW_IF_CONFIG_REG_BIT_NIC_READY, 50);
  if (ready) {
    setb(IWM_CSR_MBOX_SET_REG, IWM_CSR_MBOX_SET_REG_OS_ALIVE);
  }
  return ready;
}

bool IwmDevice::prepare_card_hw() {
  if (set_hw_ready()) return true;
  setb(IWM_CSR_DBG_LINK_PWR_MGMT_REG, IWM_CSR_RESET_LINK_PWR_MGMT_DISABLED);
  delay_us(1000);
  for (int ntries = 0; ntries < 10; ntries++) {
    setb(IWM_CSR_HW_IF_CONFIG_REG, IWM_CSR_HW_IF_CONFIG_REG_PREPARE);
    for (int t = 0; t < 150000; t += 200) {
      if (set_hw_ready()) return true;
      delay_us(200);
    }
    delay_us(25000);
  }
  return false;
}

bool IwmDevice::clear_persistence_bit() {
  const uint32_t hpm = read_prph_unlocked(IWM_HPM_DEBUG);
  if (hpm != 0xA5A5A5A0u && (hpm & IWM_HPM_PERSISTENCE_BIT)) {
    const uint32_t wprot = read_prph_unlocked(IWM_PREG_PRPH_WPROT_9000);
    if (wprot & IWM_PREG_WFPM_ACCESS) {
      _log("ERR: cannot clear persistence bit (WFPM write-protected)");
      return false;
    }
    write_prph_unlocked(IWM_HPM_DEBUG, hpm & ~IWM_HPM_PERSISTENCE_BIT);
    _log("Cleared HPM persistence bit");
  }
  return true;
}

void IwmDevice::sw_reset() {
  wr(IWM_CSR_RESET, IWM_CSR_RESET_REG_FLAG_SW_RESET);
  delay_us(5000);
}

bool IwmDevice::apm_init() {
  setb(IWM_CSR_GIO_CHICKEN_BITS, IWM_CSR_GIO_CHICKEN_BITS_REG_BIT_L1A_NO_L0S_RX);
  setb(IWM_CSR_DBG_HPET_MEM_REG, IWM_CSR_DBG_HPET_MEM_REG_VAL);
  setb(IWM_CSR_HW_IF_CONFIG_REG, IWM_CSR_HW_IF_CONFIG_REG_BIT_HAP_WAKE_L1A);
  setb(IWM_CSR_GIO_REG, IWM_CSR_GIO_REG_VAL_L0S_DISABLED);

  setb(IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_FLAG_INIT_DONE);
  if (!poll_bit(IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY,
                IWM_CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY, 25000)) {
    _log("ERR: apm_init timeout waiting for MAC_CLOCK_READY (GP_CNTRL=" +
         hex32(rd(IWM_CSR_GP_CNTRL)) + ")");
    return false;
  }
  return true;
}

void IwmDevice::apm_stop() {
  setb(IWM_CSR_DBG_LINK_PWR_MGMT_REG, IWM_CSR_RESET_LINK_PWR_MGMT_DISABLED);
  setb(IWM_CSR_HW_IF_CONFIG_REG,
       IWM_CSR_HW_IF_CONFIG_REG_PREPARE | IWM_CSR_HW_IF_CONFIG_REG_ENABLE_PME);
  delay_us(1000);
  clrb(IWM_CSR_DBG_LINK_PWR_MGMT_REG, IWM_CSR_RESET_LINK_PWR_MGMT_DISABLED);
  delay_us(5000);

  setb(IWM_CSR_RESET, IWM_CSR_RESET_REG_FLAG_STOP_MASTER);
  if (!poll_bit(IWM_CSR_RESET, IWM_CSR_RESET_REG_FLAG_MASTER_DISABLED,
                IWM_CSR_RESET_REG_FLAG_MASTER_DISABLED, 1000)) {
    _log("WARN: timeout waiting for STOP_MASTER / MASTER_DISABLED");
  }
  clrb(IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_FLAG_INIT_DONE);
}

void IwmDevice::disable_interrupts() {
  wr(IWM_CSR_INT_MASK, 0);
  wr(IWM_CSR_INT, 0xFFFFFFFFu);
  wr(IWM_CSR_FH_INT_STATUS, 0xFFFFFFFFu);
}

void IwmDevice::enable_interrupts() {
  wr(IWM_CSR_INT_MASK, IWM_CSR_INI_SET_MASK);
}

void IwmDevice::enable_fwload_interrupt() {
  wr(IWM_CSR_INT_MASK, IWM_CSR_INT_BIT_FH_TX);
}

void IwmDevice::arm_close_ops() {
  /* Safety net: if this process crashes or exits unexpectedly, RegProxy replays
   * these writes in kernel/UMDF before closing the device handle so the card
   * halts all DMA into freed host RAM immediately! */
  std::vector<RegOp> ops{
      {IWM_CSR_INT_MASK, 0, 1},
      {IWM_CSR_RESET, IWM_CSR_RESET_REG_FLAG_STOP_MASTER, 2},
      {IWM_CSR_RESET, IWM_CSR_RESET_REG_FLAG_SW_RESET, 1},
      {IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_FLAG_INIT_DONE | IWM_CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ, 3},
  };
  if (!_proxy.set_close_ops(ops)) {
    _log("WARN: failed to arm RegProxy close ops");
  }
}

bool IwmDevice::start_hw(std::string &error) {
  if (!prepare_card_hw()) {
    error = "prepare_card_hw failed";
    return false;
  }
  if (!clear_persistence_bit()) {
    error = "clear_persistence_bit failed";
    return false;
  }
  sw_reset();
  if (!apm_init()) {
    error = "apm_init failed";
    return false;
  }
  /* 9000-series defaults to MSI-X; force legacy MSI/CSR_INT mode for clean MMIO polling. */
  if (nic_lock()) {
    write_prph(IWM_UREG_CHICK, IWM_UREG_CHICK_MSI_ENABLE);
    nic_unlock();
  }
  disable_interrupts();
  setb(IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_FLAG_RFKILL_WAKE_L1A_EN);
  _rfkill = (rd(IWM_CSR_GP_CNTRL) & IWM_CSR_GP_CNTRL_REG_FLAG_HW_RF_KILL_SW) == 0;
  return true;
}

void IwmDevice::stop_device() {
  if (!_proxy.is_open()) return;
  disable_interrupts();

  if (nic_lock()) {
    write_prph(IWM_SCD_TXFACT, 0);
    for (uint32_t ch = 0; ch < IWM_FH_TCSR_CHNL_NUM; ch++) {
      wr(IWM_FH_TCSR_CHNL_TX_CONFIG_REG(ch), 0);
      for (int i = 0; i < 200; i++) {
        if (rd(IWM_FH_TSSR_TX_STATUS_REG) & IWM_FH_TSSR_TX_STATUS_REG_MSK_CHNL_IDLE(ch)) break;
        delay_us(20);
      }
    }
    /* Disable MQ-RX RFH DMA */
    write_prph(IWM_RFH_RXF_DMA_CFG, 0);
    for (int i = 0; i < 1000; i++) {
      if (read_prph(IWM_RFH_GEN_STATUS) & IWM_RXF_DMA_IDLE) break;
      delay_us(10);
    }
    nic_unlock();
  }

  clrb(IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
  _nic_locks = 0;

  apm_stop();
  sw_reset();

  reset_rx_ring();
  reset_tx_ring(_cmdq);
  reset_tx_ring(_auxq);
  reset_tx_ring(_monq);
  reset_tx_ring(_aggq);
  for (auto &r : _sta_q) reset_tx_ring(r);

  disable_interrupts();
  prepare_card_hw();
}

void IwmDevice::nic_config() {
  const uint8_t radio_type = (_fw.phy_config & IWM_FW_PHY_CFG_RADIO_TYPE) >> IWM_FW_PHY_CFG_RADIO_TYPE_POS;
  const uint8_t radio_step = (_fw.phy_config & IWM_FW_PHY_CFG_RADIO_STEP) >> IWM_FW_PHY_CFG_RADIO_STEP_POS;
  const uint8_t radio_dash = (_fw.phy_config & IWM_FW_PHY_CFG_RADIO_DASH) >> IWM_FW_PHY_CFG_RADIO_DASH_POS;

  uint32_t reg_val = 0;
  reg_val |= iwm_hw_rev_step(_hw_rev) << IWM_CSR_HW_IF_CONFIG_REG_POS_MAC_STEP;
  reg_val |= iwm_hw_rev_dash(_hw_rev) << IWM_CSR_HW_IF_CONFIG_REG_POS_MAC_DASH;
  reg_val |= uint32_t(radio_type) << IWM_CSR_HW_IF_CONFIG_REG_POS_PHY_TYPE;
  reg_val |= uint32_t(radio_step) << IWM_CSR_HW_IF_CONFIG_REG_POS_PHY_STEP;
  reg_val |= uint32_t(radio_dash) << IWM_CSR_HW_IF_CONFIG_REG_POS_PHY_DASH;

  const uint32_t mask = IWM_CSR_HW_IF_CONFIG_REG_MSK_MAC_DASH |
                        IWM_CSR_HW_IF_CONFIG_REG_MSK_MAC_STEP |
                        IWM_CSR_HW_IF_CONFIG_REG_MSK_PHY_STEP |
                        IWM_CSR_HW_IF_CONFIG_REG_MSK_PHY_DASH |
                        IWM_CSR_HW_IF_CONFIG_REG_MSK_PHY_TYPE |
                        IWM_CSR_HW_IF_CONFIG_REG_BIT_RADIO_SI |
                        IWM_CSR_HW_IF_CONFIG_REG_BIT_MAC_SI;

  uint32_t val = rd(IWM_CSR_HW_IF_CONFIG_REG);
  val = (val & ~mask) | reg_val;
  wr(IWM_CSR_HW_IF_CONFIG_REG, val);
}

bool IwmDevice::nic_rx_mq_init() {
  reset_rx_ring();

  /* Populate all 512 free descriptor entries with 64-bit physical addresses */
  auto *free_descs = reinterpret_cast<uint64_t *>(_rx_free.va);
  for (unsigned i = 0; i < IWM_RX_MQ_RING_COUNT; i++) {
    free_descs[i] = htole64(_rx_bufs[i].pa);
  }
  MemoryBarrier();

  if (!nic_lock()) return false;

  write_prph(IWM_RFH_RXF_DMA_CFG, 0);
  write_prph(IWM_RFH_RXF_RXQ_ACTIVE, 0);

  write_prph64(IWM_RFH_Q0_FRBDCB_BA_LSB, _rx_free.pa);
  write_prph64(IWM_RFH_Q0_URBDCB_BA_LSB, _rx_used.pa);
  write_prph64(IWM_RFH_Q0_URBD_STTS_WPTR_LSB, _rx_stat.pa);
  write_prph(IWM_RFH_Q0_FRBDCB_WIDX, 0);
  write_prph(IWM_RFH_Q0_FRBDCB_RIDX, 0);
  write_prph(IWM_RFH_Q0_URBDCB_WIDX, 0);

  /* Queue 0 only. RB chunk size: 64B behind the CNVi, 128B on the discrete PCIe card (iwlwifi). */
  write_prph(IWM_RFH_RXF_DMA_CFG,
             IWM_RFH_DMA_EN_ENABLE_VAL |
             IWM_RFH_RXF_DMA_RB_SIZE_4K |
             IWM_RFH_RXF_DMA_MIN_RB_4_8 |
             IWM_RFH_RXF_DMA_DROP_TOO_LARGE_MASK |
             IWM_RFH_RXF_DMA_RBDCB_SIZE_512);

  write_prph(IWM_RFH_GEN_CFG,
             IWM_RFH_GEN_CFG_RFH_DMA_SNOOP |
             IWM_RFH_GEN_CFG_SERVICE_DMA_SNOOP |
             (iwm_is_discrete(_proxy.device()) ? IWM_RFH_GEN_CFG_RB_CHUNK_SIZE_128
                                               : IWM_RFH_GEN_CFG_RB_CHUNK_SIZE_64));

  const uint32_t enabled = ((1u << 0) << 16) | (1u << 0);
  write_prph(IWM_RFH_RXF_RXQ_ACTIVE, enabled);

  nic_unlock();

  wr8(IWM_CSR_INT_COALESCING, IWM_HOST_INT_TIMEOUT_DEF);
  _last_rx_doorbell = (IWM_RX_MQ_RING_COUNT - 1) & ~7u;
  wr(IWM_RFH_Q0_FRBDCB_WIDX_TRG, _last_rx_doorbell);
  return true;
}

bool IwmDevice::nic_tx_init() {
  if (!nic_lock()) return false;

  write_prph(IWM_SCD_TXFACT, 0);
  wr(IWM_FH_KW_MEM_ADDR_REG, static_cast<uint32_t>(_kw_dma.pa >> 4));

  for (uint32_t q = 0; q < IWM_MAX_QUEUES; q++) {
    uint64_t pa = 0;
    if (q == _cmdq.qid) pa = _cmdq.desc.pa;
    else if (q == _auxq.qid) pa = _auxq.desc.pa;
    else if (q == _monq.qid) pa = _monq.desc.pa;
    else if (q == _aggq.qid) pa = _aggq.desc.pa;
    else if (q == _sta_aggq.qid) pa = _sta_aggq.desc.pa;
    /* STA mgmt queues 5..8 (DQA): without their CBBC TFD base the 9560 FW
     * cannot fetch the TFD for AUTH/ASSOC and stalls TX + command path. */
    else if (q >= IWM_DQA_MIN_MGMT_QUEUE &&
             q < IWM_DQA_MIN_MGMT_QUEUE + IWM_DQA_NUM_MGMT_QUEUES)
      pa = _sta_q[q - IWM_DQA_MIN_MGMT_QUEUE].desc.pa;
    wr(IWM_FH_MEM_CBBC_QUEUE(q), static_cast<uint32_t>(pa >> 8));
  }

  set_bits_prph(IWM_SCD_GP_CTRL,
                IWM_SCD_GP_CTRL_AUTO_ACTIVE_MODE | IWM_SCD_GP_CTRL_ENABLE_31_QUEUES);

  nic_unlock();
  return true;
}

bool IwmDevice::nic_init() {
  if (!apm_init()) return false;
  nic_config();
  if (!nic_rx_mq_init()) return false;
  if (!nic_tx_init()) return false;
  setb(IWM_CSR_MAC_SHADOW_REG_CTRL, 0x800FFFFFu);
  return true;
}

/* ---- DMA Ring Allocation ---- */

bool IwmDevice::alloc_tx_ring(TxRing &ring, uint8_t qid, bool with_payload_bufs) {
  ring.qid = qid;
  ring.cur = 0;
  ring.tail = 0;
  ring.queued = 0;
  ring.desc = _dma.alloc(IWM_TX_RING_COUNT * sizeof(iwm_tfd), 256);
  if (!ring.desc) return false;
  for (unsigned i = 0; i < IWM_TX_RING_COUNT; i++) {
    ring.cmd_buf[i] = _dma.alloc(sizeof(iwm_device_cmd), 16);
    if (!ring.cmd_buf[i]) return false;
    if (with_payload_bufs) {
      ring.tx_payload[i] = _dma.alloc_page();
      if (!ring.tx_payload[i]) return false;
    }
  }
  return true;
}

void IwmDevice::reset_tx_ring(TxRing &ring) {
  if (ring.desc) std::memset(ring.desc.va, 0, ring.desc.size);
  ring.cur = 0;
  ring.tail = 0;
  ring.queued = 0;
}

void IwmDevice::reset_rx_ring() {
  _rx_cur = 0;
  _last_rx_doorbell = 0;
  if (_rx_stat) std::memset(_rx_stat.va, 0, sizeof(iwm_rb_status));
  if (_rx_used) std::memset(_rx_used.va, 0, _rx_used.size);
  for (unsigned i = 0; i < IWM_RX_MQ_RING_COUNT; i++) {
    if (_rx_bufs[i]) std::memset(_rx_bufs[i].va, 0, 16);
  }
}

bool IwmDevice::alloc_rings(std::string &error) {
  if (!enable_lock_memory_privilege()) {
    _log("WARN: SeLockMemoryPrivilege could not be enabled (trying AWE anyway)");
  }
  if (!_dma.init(kDmaScanPages, kDmaMinPages, error, kDmaCeiling32Bit)) {
    _log("WARN: <4GiB DMA init failed (" + error + "), falling back to <64GiB");
    error.clear();
    if (!_dma.init(kDmaScanPages, kDmaMinPages, error, kDmaCeiling36Bit)) {
      return false;
    }
  }

  /* Compute multi-page contiguous runs we need (max single run is ONLY 8 pages = 32 KiB!) */
  const auto pages_of = [](size_t b) { return (b + DmaPool::kPageBytes - 1) / DmaPool::kPageBytes; };
  std::vector<size_t> need;
  need.push_back(pages_of(kFwChunkMax));                                  /* 8 pages: fw_dma */
  need.push_back(pages_of(IWM_MAX_QUEUES * sizeof(iwm_agn_scd_bc_tbl)));  /* 5 pages: sched_dma */
  need.push_back(pages_of(IWM_TX_RING_COUNT * sizeof(iwm_tfd)));          /* 8 pages: cmdq desc */
  need.push_back(pages_of(IWM_TX_RING_COUNT * sizeof(iwm_tfd)));          /* 8 pages: auxq desc */
  need.push_back(pages_of(IWM_TX_RING_COUNT * sizeof(iwm_tfd)));          /* 8 pages: monq desc */
  need.push_back(pages_of(IWM_TX_RING_COUNT * sizeof(iwm_tfd)));          /* 8 pages: aggq desc */
  for (unsigned i = 0; i < IWM_AC_NUM; i++)
    need.push_back(pages_of(IWM_TX_RING_COUNT * sizeof(iwm_tfd)));        /* 8 pages: sta mgmt q desc */

  if (_fw.paging_mem_size > 0) {
    const uint32_t npages = _fw.paging_mem_size / IWM_FW_PAGING_SIZE;
    if (npages == 0) {
      error = "invalid FW paging size (< 4096 B)";
      return false;
    }
    _num_paging_blk = ((npages - 1) / IWM_NUM_OF_PAGE_PER_GROUP) + 1;
    if (_num_paging_blk >= IWM_NUM_OF_FW_PAGING_BLOCKS) {
      error = "FW paging block count exceeds hardware limit";
      return false;
    }
    _num_pages_last_blk = npages - IWM_NUM_OF_PAGE_PER_GROUP * (_num_paging_blk - 1);
    for (uint32_t i = 0; i < _num_paging_blk; i++) {
      need.push_back(pages_of(IWM_PAGING_BLOCK_SIZE)); /* 8 pages per 32 KiB paging block */
    }
  }

  for (int round = 0; round < kDmaGrowRounds && !_dma.fits(need); round++) {
    std::string why;
    if (!_dma.grow(kDmaScanPages, why)) {
      _log("DMA grow stopped: " + why);
      break;
    }
  }

  _log("DMA pool: locked " + std::to_string(_dma.pages_locked()) + " pages (<64GiB), longest run " +
       std::to_string(_dma.longest_run()) + " pages, runs_of(8)=" + std::to_string(_dma.runs_of(8)));

  if (!_dma.reserve_runs(need)) {
    error = "insufficient contiguous 36-bit DMA runs (need " + std::to_string(need.size()) + " runs up to 8 pages)";
    return false;
  }

  _fw_dma = _dma.alloc(kFwChunkMax, 4096);
  _sched_dma = _dma.alloc(IWM_MAX_QUEUES * sizeof(iwm_agn_scd_bc_tbl), 1024);
  _kw_dma = _dma.alloc_page();
  _large_cmd_dma = _dma.alloc_page();

  _rx_free = _dma.alloc(IWM_RX_MQ_RING_COUNT * sizeof(uint64_t), 256);
  _rx_used = _dma.alloc(IWM_RX_MQ_RING_COUNT * sizeof(uint32_t), 256);
  _rx_stat = _dma.alloc(sizeof(iwm_rb_status), 16);
  if (!_fw_dma || !_sched_dma || !_kw_dma || !_large_cmd_dma || !_rx_free || !_rx_used || !_rx_stat) {
    error = "failed to allocate core DMA buffers";
    return false;
  }
  for (unsigned i = 0; i < IWM_RX_MQ_RING_COUNT; i++) {
    _rx_bufs[i] = _dma.alloc_page();
    if (!_rx_bufs[i]) {
      error = "failed to allocate 512 RX pages";
      return false;
    }
  }

  if (!alloc_tx_ring(_cmdq, _cmdqid, false) ||
      !alloc_tx_ring(_auxq, _auxqid, false) ||
      !alloc_tx_ring(_monq, _monqid, true) ||
      !alloc_tx_ring(_aggq, _aggqid, true) ||
      !alloc_tx_ring(_sta_aggq, _sta_aggqid, true)) {
    error = "failed to allocate TX rings";
    return false;
  }
  for (unsigned i = 0; i < IWM_AC_NUM; i++) {
    if (!alloc_tx_ring(_sta_q[i], static_cast<uint8_t>(IWM_DQA_MIN_MGMT_QUEUE + i), true)) {
      error = "failed to allocate STA mgmt TX rings";
      return false;
    }
  }

  if (_num_paging_blk > 0) {
    _paging_blocks.resize(_num_paging_blk + 1);
    _paging_blocks[0] = _dma.alloc_page(); /* 4 KiB CSS */
    if (!_paging_blocks[0]) {
      error = "failed to allocate FW paging CSS block";
      return false;
    }
    for (uint32_t i = 1; i <= _num_paging_blk; i++) {
      _paging_blocks[i] = _dma.alloc(IWM_PAGING_BLOCK_SIZE, 4096);
      if (!_paging_blocks[i]) {
        error = "failed to allocate FW paging 32K block #" + std::to_string(i);
        return false;
      }
    }
  }

  _dma.trim();
  _log("DMA trimmed: keeping " + std::to_string(_dma.pages_used()) + " pages (" +
       std::to_string((_dma.pages_used() * 4) / 1024) + " MiB), sched_pa=" + hex32(uint32_t(_sched_dma.pa)));
  return true;
}

void IwmDevice::update_sched(uint8_t qid, uint16_t cur, uint8_t sta_id, uint16_t len) {
  auto *tbl = reinterpret_cast<iwm_agn_scd_bc_tbl *>(_sched_dma.va);
  const uint16_t bc = iwm_scd_bc_entry(sta_id, len);
  tbl[qid].tfd_offset[cur] = bc;
  if (cur < IWM_TFD_QUEUE_SIZE_BC_DUP) {
    tbl[qid].tfd_offset[IWM_TFD_QUEUE_SIZE_MAX + cur] = bc;
  }
  MemoryBarrier();
}

void IwmDevice::reset_sched(uint8_t qid, uint16_t idx, uint8_t sta_id) {
  auto *tbl = reinterpret_cast<iwm_agn_scd_bc_tbl *>(_sched_dma.va);
  const uint16_t val = iwm_scd_bc_reset(sta_id);
  tbl[qid].tfd_offset[idx] = val;
  if (idx < IWM_TFD_QUEUE_SIZE_BC_DUP) {
    tbl[qid].tfd_offset[IWM_TFD_QUEUE_SIZE_MAX + idx] = val;
  }
  MemoryBarrier();
}

/* ---- Firmware Chunk DMA & 8000/9000 Dual-CPU Boot ---- */

bool IwmDevice::load_chunk(uint32_t dst_addr, const uint8_t *data, uint32_t len) {
  std::memcpy(_fw_dma.va, data, len);
  MemoryBarrier();

  const bool extended = (dst_addr >= IWM_FW_MEM_EXTENDED_START && dst_addr <= IWM_FW_MEM_EXTENDED_END);
  if (extended) set_bits_prph(IWM_LMPM_CHICK, IWM_LMPM_CHICK_EXTENDED_ADDR_SPACE);

  _fw_chunk_done = false;
  if (!nic_lock()) return false;

  wr(IWM_FH_TCSR_CHNL_TX_CONFIG_REG(IWM_FH_SRVC_CHNL), IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_PAUSE);
  wr(IWM_FH_SRVC_CHNL_SRAM_ADDR_REG(IWM_FH_SRVC_CHNL), dst_addr);
  wr(IWM_FH_TFDIB_CTRL0_REG(IWM_FH_SRVC_CHNL), static_cast<uint32_t>(_fw_dma.pa & 0xFFFFFFFFu));
  wr(IWM_FH_TFDIB_CTRL1_REG(IWM_FH_SRVC_CHNL),
     (uint32_t(iwm_get_dma_hi_addr(_fw_dma.pa)) << IWM_FH_MEM_TFDIB_REG1_ADDR_BITSHIFT) | len);
  wr(IWM_FH_TCSR_CHNL_TX_BUF_STS_REG(IWM_FH_SRVC_CHNL),
     (1u << IWM_FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_NUM) |
     (1u << IWM_FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_IDX) |
     IWM_FH_TCSR_CHNL_TX_BUF_STS_REG_VAL_TFDB_VALID);
  wr(IWM_FH_TCSR_CHNL_TX_CONFIG_REG(IWM_FH_SRVC_CHNL),
     IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE |
     IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_DISABLE |
     IWM_FH_TCSR_TX_CONFIG_REG_VAL_CIRQ_HOST_ENDTFD);

  nic_unlock();

  _intr_poll = true;
  const bool ok = wait_for([&] { return _fw_chunk_done; }, 1000);
  _intr_poll = false;
  if (extended) clear_bits_prph(IWM_LMPM_CHICK, IWM_LMPM_CHICK_EXTENDED_ADDR_SPACE);

  if (!ok) {
    _log("ERR: FW chunk timeout dst=" + hex32(dst_addr) + " len=" + std::to_string(len) +
         " CSR_INT=" + hex32(rd(IWM_CSR_INT)) + " FH_INT=" + hex32(rd(IWM_CSR_FH_INT_STATUS)));
  }
  return ok;
}

bool IwmDevice::load_sect(uint32_t dst_addr, const uint8_t *data, uint32_t len) {
  for (uint32_t off = 0; off < len; off += kFwChunkMax) {
    const uint32_t n = std::min<uint32_t>(kFwChunkMax, len - off);
    if (!load_chunk(dst_addr + off, data + off, n)) return false;
  }
  return true;
}

bool IwmDevice::load_cpu_sections(const std::vector<IwmFwSect> &sects, int cpu, size_t &idx) {
  const int shift = (cpu == 1) ? 0 : 16;
  uint32_t sec_num = 1;
  if (cpu == 1) idx = 0;
  else idx++;

  for (; idx < sects.size(); idx++) {
    const auto &s = sects[idx];
    if (!s.data || s.devoff == IWM_CPU1_CPU2_SEPARATOR_SECTION ||
        s.devoff == IWM_PAGING_SEPARATOR_SECTION) {
      break;
    }
    if (!load_sect(s.devoff, s.data, s.len)) return false;
    if (!nic_lock()) return false;
    const uint32_t val = rd(IWM_FH_UCODE_LOAD_STATUS) | (sec_num << shift);
    wr(IWM_FH_UCODE_LOAD_STATUS, val);
    sec_num = (sec_num << 1) | 1u;
    nic_unlock();
  }

  if (!nic_lock()) return false;
  wr(IWM_FH_UCODE_LOAD_STATUS, (cpu == 1) ? 0x0000FFFFu : 0xFFFFFFFFu);
  nic_unlock();
  return true;
}

bool IwmDevice::load_ucode_wait_alive(IwmUcodeType type, std::string &error) {
  const char *tname = (type == IwmUcodeType::Init) ? "INIT" : "REGULAR";
  const auto &sects = (type == IwmUcodeType::Init) ? _fw.init : _fw.regular;

  disable_interrupts();
  if (!nic_init()) {
    error = std::string("nic_init failed before ") + tname;
    return false;
  }
  enable_fwload_interrupt();

  _alive_seen = false;
  _alive_ok = false;

  if (!nic_lock()) {
    error = "nic_lock failed before releasing CPU reset";
    return false;
  }
  write_prph(IWM_RELEASE_CPU_RESET, IWM_RELEASE_CPU_RESET_BIT);
  nic_unlock();

  size_t idx = 0;
  if (!load_cpu_sections(sects, 1, idx)) {
    error = std::string("failed loading CPU1 sections (") + tname + ")";
    return false;
  }
  if (!load_cpu_sections(sects, 2, idx)) {
    error = std::string("failed loading CPU2 sections (") + tname + ")";
    return false;
  }

  enable_interrupts();

  if (!wait_for([&] { return _alive_seen; }, 2000)) {
    error = std::string("timeout waiting for ALIVE (") + tname + "), CSR_INT=" + hex32(rd(IWM_CSR_INT));
    dump_fw_error();
    return false;
  }
  if (!_alive_ok) {
    error = std::string("firmware ALIVE reported error (") + tname + ")";
    dump_fw_error();
    return false;
  }

  _log(std::string("FW ALIVE OK (") + tname + "): sched_base=" + hex32(_sched_base) +
       " lmac_err=" + hex32(_lmac_err_ptr) + " umac_err=" + hex32(_umac_err_ptr));

  if (!post_alive()) {
    error = std::string("post_alive failed (") + tname + ")";
    return false;
  }
  return true;
}

bool IwmDevice::enable_ac_txq(uint8_t qid, uint8_t fifo) {
  wr(IWM_HBUS_TARG_WRPTR, (uint32_t(qid) << 8) | 0u);
  write_prph(IWM_SCD_QUEUE_STATUS_BITS(qid),
             (0u << IWM_SCD_QUEUE_STTS_REG_POS_ACTIVE) |
             (1u << IWM_SCD_QUEUE_STTS_REG_POS_SCD_ACT_EN));
  write_prph(IWM_SCD_AGGR_SEL, read_prph(IWM_SCD_AGGR_SEL) & ~(1u << qid));
  write_prph(IWM_SCD_QUEUE_RDPTR(qid), 0);

  const uint32_t reg2 =
      ((IWM_FRAME_LIMIT << IWM_SCD_QUEUE_CTX_REG2_WIN_SIZE_POS) & IWM_SCD_QUEUE_CTX_REG2_WIN_SIZE_MSK) |
      ((IWM_FRAME_LIMIT << IWM_SCD_QUEUE_CTX_REG2_FRAME_LIMIT_POS) & IWM_SCD_QUEUE_CTX_REG2_FRAME_LIMIT_MSK);
  const uint32_t ctx[2] = {0, reg2};
  write_mem(_sched_base + IWM_SCD_CONTEXT_QUEUE_OFFSET(qid), ctx, 2);

  write_prph(IWM_SCD_QUEUE_STATUS_BITS(qid),
             (1u << IWM_SCD_QUEUE_STTS_REG_POS_ACTIVE) |
             (uint32_t(fifo) << IWM_SCD_QUEUE_STTS_REG_POS_TXF) |
             (1u << IWM_SCD_QUEUE_STTS_REG_POS_WSL) |
             IWM_SCD_QUEUE_STTS_REG_MSK);

  if (qid == _cmdqid) {
    write_prph(IWM_SCD_EN_CTRL, read_prph(IWM_SCD_EN_CTRL) | (1u << qid));
  }
  return true;
}

bool IwmDevice::enable_txq(uint8_t sta_id, uint8_t qid, uint8_t fifo, uint16_t ssn, uint8_t tid, uint8_t agg) {
  const uint16_t idx = ssn & 0xFFu;
  TxRing *ring = &_cmdq;
  if (qid == _auxqid) ring = &_auxq;
  else if (qid == _monqid) ring = &_monq;
  else if (qid == _aggqid) ring = &_aggq;
  else if (qid == _sta_aggqid) ring = &_sta_aggq;
  else if (qid >= IWM_DQA_MIN_MGMT_QUEUE && qid < IWM_DQA_MIN_MGMT_QUEUE + IWM_DQA_NUM_MGMT_QUEUES)
    ring = &_sta_q[qid - IWM_DQA_MIN_MGMT_QUEUE];
  ring->cur = idx;
  ring->tail = idx;
  ring->queued = 0;

  wr(IWM_HBUS_TARG_WRPTR, (uint32_t(qid) << 8) | idx);

  if (!nic_lock()) return false;
  write_prph(IWM_SCD_AGGR_SEL, agg ? (read_prph(IWM_SCD_AGGR_SEL) | (1u << qid))
                                   : (read_prph(IWM_SCD_AGGR_SEL) & ~(1u << qid)));
  write_prph(IWM_SCD_QUEUE_RDPTR(qid), ssn);

  const uint32_t reg2 =
      ((IWM_FRAME_LIMIT << IWM_SCD_QUEUE_CTX_REG2_WIN_SIZE_POS) & IWM_SCD_QUEUE_CTX_REG2_WIN_SIZE_MSK) |
      ((IWM_FRAME_LIMIT << IWM_SCD_QUEUE_CTX_REG2_FRAME_LIMIT_POS) & IWM_SCD_QUEUE_CTX_REG2_FRAME_LIMIT_MSK);
  const uint32_t ctx[2] = {0, reg2};
  write_mem(_sched_base + IWM_SCD_CONTEXT_QUEUE_OFFSET(qid), ctx, 2);

  write_prph(IWM_SCD_QUEUE_STATUS_BITS(qid),
             (1u << IWM_SCD_QUEUE_STTS_REG_POS_ACTIVE) |
             (uint32_t(fifo) << IWM_SCD_QUEUE_STTS_REG_POS_TXF) |
             (1u << IWM_SCD_QUEUE_STTS_REG_POS_WSL) |
             IWM_SCD_QUEUE_STTS_REG_MSK);
  write_prph(IWM_SCD_EN_CTRL, read_prph(IWM_SCD_EN_CTRL) | (1u << qid));
  nic_unlock();

  iwm_scd_txq_cfg_cmd cmd{};
  cmd.scd_queue = qid;
  cmd.enable = IWM_SCD_CFG_ENABLE_QUEUE;
  cmd.window = IWM_FRAME_LIMIT;
  cmd.sta_id = sta_id;
  cmd.ssn = htole16(ssn);
  cmd.tx_fifo = fifo;
  cmd.aggregate = agg;
  cmd.tid = tid;

  const int err = send_cmd(IWM_SCD_QUEUE_CFG, &cmd, sizeof(cmd), false);
  if (err) {
    _log("ERR: SCD_QUEUE_CFG qid=" + std::to_string(qid) + " sta=" + std::to_string(sta_id) + " err=" + std::to_string(err));
    return false;
  }
  if (nic_lock()) {
    write_prph(IWM_SCD_EN_CTRL, read_prph(IWM_SCD_EN_CTRL) | (1u << qid));
    nic_unlock();
  }
  return true;
}

bool IwmDevice::disable_txq(uint8_t sta_id, uint8_t qid, uint8_t tid) {
  iwm_scd_txq_cfg_cmd cmd{};
  cmd.scd_queue = qid;
  cmd.enable = IWM_SCD_CFG_DISABLE_QUEUE;
  cmd.sta_id = sta_id;
  cmd.tid = tid;
  const int err = send_cmd(IWM_SCD_QUEUE_CFG, &cmd, sizeof(cmd), false);
  if (err) {
    _log("ERR: SCD_QUEUE_CFG(disable) qid=" + std::to_string(qid) +
         " sta=" + std::to_string(sta_id) + " err=" + std::to_string(err));
    return false;
  }
  return true;
}

bool IwmDevice::post_alive() {
  /* Clear TX scheduler SRAM context */
  const unsigned nwords = (IWM_SCD_TRANS_TBL_MEM_UPPER_BOUND - IWM_SCD_CONTEXT_MEM_LOWER_BOUND) / 4;
  if (!write_mem(_sched_base + IWM_SCD_CONTEXT_MEM_LOWER_BOUND, nullptr, nwords)) return false;

  if (!nic_lock()) return false;
  write_prph(IWM_SCD_DRAM_BASE_ADDR, static_cast<uint32_t>(_sched_dma.pa >> 10));
  write_prph(IWM_SCD_CHAINEXT_EN, 0);

  enable_ac_txq(_cmdqid, IWM_TX_FIFO_CMD);
  write_prph(IWM_SCD_TXFACT, 0xFF);

  for (uint32_t ch = 0; ch < IWM_FH_TCSR_CHNL_NUM; ch++) {
    wr(IWM_FH_TCSR_CHNL_TX_CONFIG_REG(ch),
       IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE |
       IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_ENABLE);
  }
  setb(IWM_FH_TX_CHICKEN_BITS_REG, IWM_FH_TX_CHICKEN_BITS_SCD_AUTO_RETRY_EN);
  nic_unlock();
  return true;
}

bool IwmDevice::setup_and_send_paging() {
  if (_num_paging_blk == 0) return true;

  /* Locate CSS & paging image sections after IWM_PAGING_SEPARATOR_SECTION in regular FW */
  size_t sec_idx = _fw.regular.size();
  for (size_t i = 0; i < _fw.regular.size(); i++) {
    if (_fw.regular[i].devoff == IWM_PAGING_SEPARATOR_SECTION) {
      sec_idx = i + 1;
      break;
    }
  }
  if (sec_idx + 1 >= _fw.regular.size()) {
    _log("ERR: FW missing paging CSS/image sections");
    return false;
  }

  /* Copy CSS (4 KiB max) to paging_blocks[0] */
  const auto &css = _fw.regular[sec_idx];
  const auto &img = _fw.regular[sec_idx + 1];
  const size_t full_blocks_bytes = size_t(_num_paging_blk - 1) * IWM_PAGING_BLOCK_SIZE;
  const size_t last_bytes = size_t(_num_pages_last_blk) * IWM_FW_PAGING_SIZE;
  if (img.len < full_blocks_bytes + last_bytes) {
    _log("ERR: FW paging image truncated (" + std::to_string(img.len) + " < " +
         std::to_string(full_blocks_bytes + last_bytes) + ")");
    return false;
  }
  std::memset(_paging_blocks[0].va, 0, IWM_FW_PAGING_SIZE);
  std::memcpy(_paging_blocks[0].va, css.data, std::min<size_t>(css.len, IWM_FW_PAGING_SIZE));

  /* Copy 32 KiB paging blocks 1.._num_paging_blk */
  size_t off = 0;
  for (uint32_t i = 1; i < _num_paging_blk; i++) {
    std::memcpy(_paging_blocks[i].va, img.data + off, IWM_PAGING_BLOCK_SIZE);
    off += IWM_PAGING_BLOCK_SIZE;
  }
  if (_num_pages_last_blk > 0) {
    std::memset(_paging_blocks[_num_paging_blk].va, 0, IWM_PAGING_BLOCK_SIZE);
    std::memcpy(_paging_blocks[_num_paging_blk].va, img.data + off, last_bytes);
  }
  MemoryBarrier();

  iwm_fw_paging_cmd cmd{};
  cmd.flags = htole32(IWM_PAGING_CMD_IS_SECURED | IWM_PAGING_CMD_IS_ENABLED | _num_pages_last_blk);
  cmd.block_size = htole32(IWM_BLOCK_2_EXP_SIZE);
  cmd.block_num = htole32(_num_paging_blk);
  for (uint32_t i = 0; i <= _num_paging_blk; i++) {
    cmd.device_phy_addr[i] = htole32(static_cast<uint32_t>(_paging_blocks[i].pa >> IWM_PAGE_2_EXP_SIZE));
  }

  const int err = send_cmd(IWM_WIDE_ID(IWM_LONG_GROUP, IWM_FW_PAGING_BLOCK_CMD), &cmd, sizeof(cmd), false);
  if (err) _log("ERR: FW_PAGING_BLOCK_CMD failed (" + std::to_string(err) + ")");
  else _log("FW paging configured (" + std::to_string(_num_paging_blk) + " x 32K blocks + CSS)");
  return err == 0;
}

/* ---- Host Command Transport & RX Ring Polling ---- */

int IwmDevice::send_cmd(uint32_t cmd_id, const void *data, size_t len, bool want_resp,
                        std::vector<uint8_t> *resp_out, bool async) {
  if (_fw_error || _proxy.failed()) return -1;

  const uint8_t grp = iwm_cmd_groupid(cmd_id);
  const uint8_t op = iwm_cmd_opcode(cmd_id);
  const size_t hdrlen = (grp != 0) ? sizeof(iwm_cmd_header_wide) : sizeof(iwm_cmd_header);
  const size_t datasz = (grp != 0) ? (IWM_DEF_CMD_PAYLOAD_SIZE - 4) : IWM_DEF_CMD_PAYLOAD_SIZE;

  if (hdrlen + len > 4092) return -2;

  const uint16_t idx = _cmdq.cur;
  DmaBuf buf = (len > datasz) ? _large_cmd_dma : _cmdq.cmd_buf[idx];
  auto *devcmd = reinterpret_cast<iwm_device_cmd *>(buf.va);

  uint8_t *dst = nullptr;
  if (grp != 0) {
    devcmd->hdr_wide.opcode = op;
    devcmd->hdr_wide.group_id = grp;
    devcmd->hdr_wide.idx = static_cast<uint8_t>(idx);
    devcmd->hdr_wide.qid = _cmdq.qid;
    devcmd->hdr_wide.length = htole16(static_cast<uint16_t>(len));
    devcmd->hdr_wide.reserved = 0;
    devcmd->hdr_wide.version = 0;
    dst = devcmd->data_wide;
  } else {
    devcmd->hdr.code = op;
    devcmd->hdr.flags = 0;
    devcmd->hdr.idx = static_cast<uint8_t>(idx);
    devcmd->hdr.qid = _cmdq.qid;
    dst = devcmd->data;
  }
  if (len > 0 && data) std::memcpy(dst, data, len);

  auto *descs = reinterpret_cast<iwm_tfd *>(_cmdq.desc.va);
  iwm_tfd &d = descs[idx];
  std::memset(&d, 0, sizeof(d));
  d.num_tbs = 1;
  d.tbs[0].lo = htole32(static_cast<uint32_t>(buf.pa & 0xFFFFFFFFu));
  d.tbs[0].hi_n_len = htole16(static_cast<uint16_t>(
      iwm_get_dma_hi_addr(buf.pa) | ((hdrlen + len) << 4)));
  MemoryBarrier();

  _cmd_waiting = !async;
  _cmd_wait_idx = static_cast<uint8_t>(idx);
  _cmd_done = false;
  _cmd_failed = false;
  _cmd_resp.clear();

  update_sched(_cmdq.qid, idx, 0, 0);
  _cmdq.cur = static_cast<uint16_t>((_cmdq.cur + 1) % IWM_TX_RING_COUNT);
  wr(IWM_HBUS_TARG_WRPTR, (uint32_t(_cmdq.qid) << 8) | _cmdq.cur);

  if (async) return 0;

  const bool got = wait_for([&] { return _cmd_done; }, 2000);
  _cmd_waiting = false;
  if (!got) {
    _log("ERR: command " + hex16(uint16_t(cmd_id)) + " timed out (idx=" + std::to_string(idx) + ")");
    if (_fw_error) dump_fw_error();
    return -3;
  }
  if (_cmd_failed) {
    _log("ERR: command " + hex16(uint16_t(cmd_id)) + " rejected by FW (FAILED flag)");
    return -4;
  }
  if (want_resp && resp_out) {
    *resp_out = std::move(_cmd_resp);
  }
  return 0;
}

int IwmDevice::send_cmd_status(uint32_t cmd_id, const void *data, size_t len, uint32_t *status_out) {
  std::vector<uint8_t> resp;
  const int err = send_cmd(cmd_id, data, len, true, &resp);
  if (err) return err;
  if (resp.size() < sizeof(uint32_t)) return -5;
  uint32_t st = 0;
  std::memcpy(&st, resp.data(), 4);
  if (status_out) *status_out = le32toh(st);
  return 0;
}

bool IwmDevice::wait_for(const std::function<bool()> &pred, unsigned timeout_ms) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (!pred()) {
    if (poll_once(nullptr) < 0) return false;
    if (pred()) return true;
    if (std::chrono::steady_clock::now() >= deadline) return false;
    delay_us(200);
  }
  return true;
}

int IwmDevice::poll(const RxFn &on_rx) {
  const RxFn *prev = _active_rx_cb;
  _active_rx_cb = &on_rx;
  drain_deferred_rx();
  const int n = poll_once(&on_rx);
  _reorder.expire(now_us());
  _active_rx_cb = prev;
  return n;
}

int IwmDevice::poll_intr_now() {
  const uint32_t r1 = rd(IWM_CSR_INT);
  if (r1 == 0xFFFFFFFFu || (r1 & 0xFFFFFFF0u) == 0xA5A5A5A0u) {
    _log("ERR: card returned " + hex32(r1) + " on CSR_INT");
    _fw_error = true;
    return -1;
  }
  if (r1 != 0) {
    wr(IWM_CSR_INT, r1);
    if (r1 & IWM_CSR_INT_BIT_FH_TX) {
      wr(IWM_CSR_FH_INT_STATUS, IWM_CSR_FH_INT_TX_MASK);
      _fw_chunk_done = true;
    }
    if (r1 & (IWM_CSR_INT_BIT_FH_RX | IWM_CSR_INT_BIT_SW_RX)) {
      wr(IWM_CSR_FH_INT_STATUS, IWM_CSR_FH_INT_RX_MASK);
    }
    if (r1 & (IWM_CSR_INT_BIT_SW_ERR | IWM_CSR_INT_BIT_HW_ERR)) {
      _log("ERR: fatal interrupt CSR_INT=" + hex32(r1) + " FH_INT=" + hex32(rd(IWM_CSR_FH_INT_STATUS)));
      _fw_error = true;
      dump_fw_error();
      return -1;
    }
  }
  return 0;
}

int IwmDevice::poll_once(const RxFn *on_rx) {
  /* CSR_INT is a register-proxy read: one DeviceIoControl per read through the
   * winawdl driver. Reading it on every loop pass cost ~0.75 core at idle. RX
   * and command completions are polled from the DMA rings (closed_rb_num and
   * the cmd queue) directly, so CSR_INT is read only while boot waits for
   * FH_TX chunk completion (_intr_poll) and by the main loop's periodic
   * health check (poll_intr_now). */
  if (_intr_poll && poll_intr_now() < 0) return -1;

  /* Drain MQ-RX ring directly from hardware-updated closed_rb_num */
  const auto *stat = reinterpret_cast<volatile iwm_rb_status *>(_rx_stat.va);
  if (!stat) return 0;

  MemoryBarrier();
  const unsigned hw = static_cast<unsigned>(le16toh(stat->closed_rb_num) & 0x0FFFu) & (IWM_RX_MQ_RING_COUNT - 1);
  int processed = 0;
  while (_rx_cur != hw) {
    handle_rx_slot(_rx_cur, on_rx);
    _rx_cur = (_rx_cur + 1) & (IWM_RX_MQ_RING_COUNT - 1);
    processed++;
    _rb_n++;
  }
  if (processed > 0) {
    const unsigned w = ((_rx_cur == 0) ? (IWM_RX_MQ_RING_COUNT - 1) : (_rx_cur - 1)) & ~7u;
    if (w != _last_rx_doorbell) {
      _last_rx_doorbell = w;
      wr(IWM_RFH_Q0_FRBDCB_WIDX_TRG, w);
    }
  }
  return processed;
}
