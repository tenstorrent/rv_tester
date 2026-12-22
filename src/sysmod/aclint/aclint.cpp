// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <sstream>
#include "src/sysmod/aclint/aclint.h"
#include "src/transactors/axi_sw/axi_sw_mst_rpc.h"
#include "cvm/plusargs.hpp"
#include "cvm/logger.hpp"
#include "nlohmann/json.hpp"

DEFINE_uint64(aclint_mtime_offset, 0, "ACLINT mtime MMR offset from device base");
DEFINE_uint64(aclint_mtimecmp0_offset, 0, "ACLINT mtimecmp0 MMR offset from device base (stride 8 per hart)");
DEFINE_uint64(aclint_num_mtimecmp, 0, "Number of mtimecmp registers to be modelled");
DEFINE_uint64(aclint_shared_mtimecmp_offset, UINT64_MAX, "Offset from device base of one more mtimecmp register that is not tied to a hart; storage only (default: none)");
DEFINE_string(aclint_mmr_json_path, "", "JSON list of project-defined ACLINT MMRs modelled as plain storage");
DEFINE_uint64(aclint_ctime_addr, 0, "Hart 0 CTIME MMR address written on an mtime write (0 disables the broadcast)");
DEFINE_uint64(aclint_ctime_hart_stride, 0, "Address step between consecutive harts' CTIME MMRs; a broadcast writes every enabled hart (0: hart 0 only)");

DEFINE_uint64(aclint_local_sync_latency, 0, "Two-phase sync latency Y in mtime units: CTIME is written with mtime+Y");
DEFINE_uint64(aclint_timer_update_latency, 0, "Two-phase timer update latency Z in mtime units: the commit strobe fires at mtime+Y-Z");
DEFINE_uint64(aclint_sync_stage_ref_cycles, 0, "Two-phase sync: reference clock cycles between the CTIME writes and the first commit evaluation");
DEFINE_uint64(aclint_sync_strobe_cycles, 1, "Two-phase sync: commit strobe width in model clock cycles");
DEFINE_uint64(aclint_time_cfg_csr_addr, 0, "Address of the hart CSR that selects the time sync mode and the tick increment (0 disables tracking)");
DEFINE_uint64(aclint_time_cfg_csr_reset, 0, "Reset value of that CSR");
DEFINE_uint64(aclint_time_cfg_single_step_bit, 0, "Bit of that CSR: set selects the single-write broadcast, clear the two-phase sync");
DEFINE_uint64(aclint_time_cfg_incr_lsb, 0, "LSB of the tick increment field of that CSR");
DEFINE_uint64(aclint_time_cfg_incr_width, 0, "Width of the tick increment field, at most 8 (0: fixed increment); a field value of 0 selects the default increment");

extern "C" {
void aclint_set_mtimecmp(unsigned hartid, unsigned long val);
void aclint_set_mtime(unsigned long val);
unsigned long aclint_get_mtime();
void aclint_set_tick_incr(unsigned char tick_incr);
void aclint_sync_start(unsigned long commit_mtime, unsigned stage_ref_cycles, unsigned strobe_cycles);
int aclint_sync_active();
void aclint_note_ctime_wr(unsigned long value);
}

namespace {
aclint* g_aclint = nullptr;
} // namespace

// Called from aclint.sv when the commit strobe starts.
extern "C" void aclint_sync_pulse(unsigned long mtime, unsigned long target) {
  if (g_aclint)
    g_aclint->syncPulse(mtime, target);
}

namespace {
uint16_t local_sync_latency() { return uint16_t(FLAGS_aclint_local_sync_latency > 65535 ? 65535 : FLAGS_aclint_local_sync_latency); }
uint8_t timer_update_latency() { return uint8_t(FLAGS_aclint_timer_update_latency > 255 ? 255 : FLAGS_aclint_timer_update_latency); }

// Fields of the tracked CSR value.
bool single_step(uint64_t csr) { return ((csr >> (FLAGS_aclint_time_cfg_single_step_bit & 63)) & 1) != 0; }
uint8_t tick_incr(uint64_t csr) {
  const unsigned width = unsigned(std::min<uint64_t>(FLAGS_aclint_time_cfg_incr_width, 8));
  const uint8_t field = uint8_t((csr >> (FLAGS_aclint_time_cfg_incr_lsb & 63)) & ((1u << width) - 1));
  return field != 0 ? field : aclint::DEFAULT_TICK_INCR;
}

// Values are numbers or strings in any strtoull base-0 notation.
uint64_t json_u64(const nlohmann::json& el, const char* key, uint64_t dflt) {
  if (!el.contains(key))
    return dflt;
  const auto& v = el.at(key);
  return v.is_string() ? std::stoull(v.get<std::string>(), nullptr, 0) : v.get<uint64_t>();
}
} // namespace

aclint::aclint(const std::string& tag, uint64_t addr, uint64_t size, unsigned hartCount,
               cvm::topology::loc_t loc,
               cvm::topology::loc_t axiMstLoc, uint64_t ctimeAddr)
    : device(tag, addr, size, loc, &aclint::write, &aclint::read, this), hartCount_(hartCount), broadcastHarts_(hartCount),
      numHartCmp_(FLAGS_aclint_num_mtimecmp != 0 ? unsigned(FLAGS_aclint_num_mtimecmp) : hartCount),
      sharedCmp_(FLAGS_aclint_shared_mtimecmp_offset != UINT64_MAX), soft_(hartCount),
      timeCompare_(numHartCmp_ + (sharedCmp_ ? 1 : 0), MTIMECMP_RESET), svLoc_(cvm::topology::get_from_type("ACLINT", 0)),
      axiMstLoc_(axiMstLoc), ctimeAddr_(ctimeAddr),
      localSync_(FLAGS_aclint_time_cfg_csr_addr != 0 && !single_step(FLAGS_aclint_time_cfg_csr_reset)),
      timeCfgCsr_(hartCount, FLAGS_aclint_time_cfg_csr_reset) {

  g_aclint = this;
  if (axiMstLoc_ != cvm::topology::null)
    writeRespChannel_ = cvm::registry::messenger.channel<transactor::write_response_t>(axiMstLoc_);

  cvm::log(cvm::NONE, "ACLINT Model initialized with hart count: " + std::to_string(hartCount_) + "\n");
  loadMmrs(FLAGS_aclint_mmr_json_path);
  cvm::log(cvm::NONE, "ACLINT Model config: local_sync_latency(Y)={} timer_update_latency(Z)={} ctime_addr={:#x} ctime_hart_stride={:#x} mtimecmp={} project MMRs={}\n",
           local_sync_latency(), timer_update_latency(), ctimeAddr_, FLAGS_aclint_ctime_hart_stride, timeCompare_.size(), mmrs_.size());

  std::ifstream ifs;
  if (load_snapshot(ifs)) {
    std::string line;
    while (std::getline(ifs, line)) {
      // expect aclint format
      std::string type, val;

      std::istringstream iss(line);
      iss >> type;

      if (type == "cmp") {
        iss >> val;
        uint64_t num = strtoull(val.c_str(), nullptr, 0);
        iss >> val;
        if (num >= timeCompare_.size()) {
          cvm::log(cvm::ERROR, "MTIMECMP index " + std::to_string(num) + " out of range for " + tag + "\n");
          return;
        }
        timeCompare_.at(num) = strtoull(val.c_str(), nullptr, 0);
      } else {
        cvm::log(cvm::ERROR, "Unrecognized line " + type + " for " + tag + "\n");
        return;
      }
    }

    ifs.close();
  }
}

aclint::~aclint() {
  std::stringstream ss;
  // mtime is free-running in SV; only the compare values are worth saving.
  for (unsigned i = 0; i < timeCompare_.size(); i++) {
    ss << "cmp " << std::dec << i << " " << timeCompare_.at(i) << '\n';
  }

  save_snapshot(ss);
  if (g_aclint == this)
    g_aclint = nullptr;
}

void aclint::trackCsrWrite(unsigned hart, uint64_t addr, uint64_t mask, uint64_t data) {
  if (FLAGS_aclint_time_cfg_csr_addr == 0 || addr != FLAGS_aclint_time_cfg_csr_addr || hart >= timeCfgCsr_.size())
    return;
  uint64_t& shadow = timeCfgCsr_[hart];
  shadow = (shadow & ~mask) | (data & mask);

  const bool local_sync = !single_step(shadow);
  const uint8_t incr = tick_incr(shadow);
  if (local_sync == localSync_ && incr == tickIncr_)
    return;

  // One model serves every hart, so the last write wins; harts programmed
  // differently cannot all be matched.
  localSync_ = local_sync;
  tickIncr_ = incr;
  cvm::log(cvm::LOW, "[ACLINT] hart {} time config CSR write ({:#x}): two_phase={} tick_incr={}\n", hart, shadow, localSync_, tickIncr_);
  cvm::registry::callbacks.call(svLoc_, [this] { aclint_set_tick_incr(tickIncr_); });
}

int aclint::mtimecmpIndex(uint64_t offset) const {
  const uint64_t base = FLAGS_aclint_mtimecmp0_offset;
  if (offset >= base && offset < base + uint64_t(numHartCmp_) * 8)
    return int((offset - base) / 8);
  return (sharedCmp_ && offset == FLAGS_aclint_shared_mtimecmp_offset) ? int(numHartCmp_) : -1;
}

// Entry: name, offset; optional count (consecutive 8-byte registers), reset,
// wmask (writable bits), access ("rw" or "ro", a write to "ro" answers DECERR).
void aclint::loadMmrs(const std::string& path) {
  if (path.empty())
    return;
  std::ifstream f(path);
  if (!f.good()) {
    cvm::log(cvm::ERROR, "Error: [ACLINT] cannot open MMR file {}\n", path);
    return;
  }
  try {
    for (const auto& el : nlohmann::json::parse(f)) {
      const std::string name = el.at("name");
      const std::string access = el.value("access", "rw");
      if (access != "rw" && access != "ro")
        throw std::invalid_argument(name + ": access " + access + " is not rw or ro");
      const uint64_t offset = json_u64(el, "offset", ~uint64_t(0));
      const uint64_t count = json_u64(el, "count", 1);
      const mmr_t m{name, json_u64(el, "reset", 0), json_u64(el, "wmask", ~uint64_t(0)), access == "rw"};
      for (uint64_t i = 0; i < count; ++i) {
        const uint64_t off = offset + i * 8;
        const bool legal = (off & 0x7) == 0 && off < size() && off != FLAGS_aclint_mtime_offset && mtimecmpIndex(off) < 0;
        if (!legal || !mmrs_.emplace(off, m).second)
          throw std::invalid_argument(fmt::format("{}: offset {:#x} is missing, unaligned, outside the device or already modelled", name, off));
        if (count > 1)
          mmrs_.at(off).name += std::to_string(i);
      }
    }
  } catch (const std::exception& e) {
    cvm::log(cvm::ERROR, "Error: [ACLINT] MMR file {}: {}\n", path, e.what());
  }
}

cvm::messenger::task<std::uint8_t> aclint::read(const read_t& dr, data_t& data) {
  const auto& r = dr.r;
  auto& addr = r.addr;
  auto& length = r.length;

  uint64_t byteOffset = addr - device::addr();
  uint64_t mmrRegOffset = byteOffset & ~uint64_t(0x7);
  bool upperWord = (byteOffset & 0x4) != 0;

  if (length != 4 && length != 8) {
    cvm::log(cvm::LOW, "[ACLINT] read offset {:#x} length {} unsupported: DECERR\n", byteOffset, length);
    co_return axi::RESP_DECERR;
  }

  uint64_t reg = 0;
  const int cmpIx = mtimecmpIndex(mmrRegOffset);
  const auto mmr = mmrs_.find(mmrRegOffset);
  if (mmrRegOffset == FLAGS_aclint_mtime_offset) {
    cvm::registry::callbacks.call(svLoc_, [&reg] { reg = aclint_get_mtime(); }); // live mtime from SV.
  } else if (cmpIx >= 0) {
    reg = timeCompare_.at(cmpIx);
  } else if (mmr != mmrs_.end()) {
    reg = mmr->second.value;
  } else {
    cvm::log(cvm::LOW, "[ACLINT] read of unmodelled MMR offset {:#x}: DECERR\n", mmrRegOffset);
    co_return axi::RESP_DECERR;
  }

  if (length == 4)
    reg = upperWord ? (reg >> 32) : (reg & 0xffffffffULL);
  serializeInt(reg, length, data);
  co_return axi::RESP_OKAY;
}

cvm::messenger::task<std::uint8_t> aclint::write(const transactor::write_t& w) {
  auto& addr = w.addr;
  auto& length = w.length;
  auto& data = w.data;

  uint64_t byteOffset = addr - device::addr();
  uint64_t mmrRegOffset = byteOffset & ~uint64_t(0x7);
  bool upperWord = (byteOffset & 0x4) != 0;

  if (length != 4 && length != 8) {
    cvm::log(cvm::LOW, "[ACLINT] write offset {:#x} length {} unsupported: DECERR\n", byteOffset, length);
    co_return axi::RESP_DECERR;
  }

  uint64_t wdata = 0;
  for (size_t i = 0; i < length && i < 8; ++i)
    wdata |= uint64_t(data[i]) << (i * 8);

  auto merge = [&](uint64_t old) -> uint64_t {
    if (length == 8)
      return wdata;
    if (upperWord)
      return (old & 0x00000000ffffffffULL) | ((wdata & 0xffffffffULL) << 32);
    return (old & 0xffffffff00000000ULL) | (wdata & 0xffffffffULL);
  };
  const int cmpIx = mtimecmpIndex(mmrRegOffset);
  const auto mmr = mmrs_.find(mmrRegOffset);
  if (mmrRegOffset == FLAGS_aclint_mtime_offset) {
    uint64_t x = 0;
    cvm::registry::callbacks.call(svLoc_, [&x, &merge] {
      x = merge(aclint_get_mtime());
      aclint_set_mtime(x);
    });
    cvm::log(cvm::MEDIUM, "[ACLINT] mtime write {:#x}: time sync requested\n", x);
    startSync(x);
  } else if (cmpIx >= 0) {
    const uint64_t cmp = timeCompare_.at(cmpIx) = merge(timeCompare_.at(cmpIx));
    // SV holds a compare per populated hart; the rest is storage.
    if (unsigned(cmpIx) < numHartCmp_)
      cvm::registry::callbacks.call(svLoc_, [cmp, cmpIx] { aclint_set_mtimecmp(unsigned(cmpIx), cmp); });
  } else if (mmr != mmrs_.end() && mmr->second.writable) {
    mmr_t& m = mmr->second;
    m.value = (m.value & ~m.wmask) | (merge(m.value) & m.wmask);
  } else {
    cvm::log(cvm::LOW, "[ACLINT] write of {} MMR offset {:#x}: DECERR\n", mmr != mmrs_.end() ? "read-only" : "unmodelled", mmrRegOffset);
    co_return axi::RESP_DECERR;
  }
  co_return axi::RESP_OKAY;
}

void aclint::startSync(uint64_t x) {
  if (ctimeAddr_ == 0)
    return; // Time broadcast not configured for this instance.
  // A CTIME write is not replicated downstream: each hart takes its own write.
  const unsigned harts = FLAGS_aclint_ctime_hart_stride != 0 ? broadcastHarts_ : 1;

  if (!localSync_) {
    // The harts load CTIME on the write itself, no commit strobe.
    cvm::log(cvm::MEDIUM, "[ACLINT] single-write time broadcast mtime={:#x}\n", x);
    writeCtime(x, harts);
    return;
  }

  // One commit strobe serves one staged value, so a trigger while a sync is
  // in flight is dropped.
  bool active = false;
  cvm::registry::callbacks.call(svLoc_, [&active] { active = aclint_sync_active() != 0; });
  if (active) {
    cvm::log(cvm::LOW, "[ACLINT] time sync trigger dropped, previous sync still in flight (mtime={:#x})\n", x);
    return;
  }
  const uint64_t y = local_sync_latency();
  const uint64_t z = timer_update_latency();
  const uint64_t target = x + y;
  const uint64_t commit = target > z ? target - z : 0;
  cvm::log(cvm::MEDIUM, "[ACLINT] two-phase time sync X={:#x} target X+Y={:#x} commit X+Y-Z={:#x}\n", x, target, commit);
  writeCtime(target, harts);
  cvm::registry::callbacks.call(svLoc_, [commit] {
    aclint_sync_start(commit, unsigned(FLAGS_aclint_sync_stage_ref_cycles), unsigned(std::max<uint64_t>(FLAGS_aclint_sync_strobe_cycles, 1)));
  });
}

void aclint::syncPulse(uint64_t mtime, uint64_t target) {
  cvm::log(cvm::MEDIUM, "[ACLINT] time sync pulse delivered at mtime={:#x}: CTIME {:#x} committed\n", mtime, target);
}

void aclint::writeCtime(uint64_t value, unsigned harts) {
  // One 8-byte beat with all strobes: the core accepts no partial CTIME write.
  std::vector<uint8_t> data_vec(8, 0);
  std::vector<bool> strb(8, true);
  uint64_t t = value;
  for (int i = 0; i < 8; ++i, t >>= 8)
    data_vec[i] = t & 0xff;

  auto* l = +[](aclint* self, transactor::write_request_t req, uint64_t value) -> cvm::messenger::task<void> {
    axi::id_t id;
    if (!cvm::registry::messenger.call<axi_sw_mst_push_write_request_rpc>(self->axiMstLoc_, req, id)) {
      cvm::log(cvm::ERROR, "Error: [ACLINT] no AXI id for CTIME write addr={:#x}\n", req.addr);
      co_return;
    }
    self->ctimeWrOutstanding_++;
    auto resp = co_await cvm::registry::messenger.wait<transactor::write_response_t>(
        self->writeRespChannel_, [id](const transactor::write_response_t& wr) { return wr.id == id; });
    if (--self->ctimeWrOutstanding_ == 0)
      cvm::registry::messenger.clear_channel<transactor::write_response_t>(self->writeRespChannel_);
    if (resp.resp != axi::RESP_OKAY)
      cvm::log(cvm::ERROR, "Error: [ACLINT] CTIME write {:#x} (addr={:#x}) failed with resp {}\n", value, req.addr, resp.resp);
    else
      cvm::log(cvm::MEDIUM, "[ACLINT] CTIME write {:#x} delivered (addr={:#x})\n", value, req.addr);
    co_return;
  };
  for (unsigned h = 0; h < harts; ++h) {
    transactor::write_request_t req{ctimeAddr_ + uint64_t(h) * FLAGS_aclint_ctime_hart_stride, 8, data_vec, strb, false};
    cvm::registry::messenger.fork(l, this, req, value);
  }

  cvm::registry::callbacks.call(svLoc_, [value] { aclint_note_ctime_wr(value); });
}
