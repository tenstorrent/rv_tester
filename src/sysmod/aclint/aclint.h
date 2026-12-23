// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

// -*- c++ -*-

#pragma once

#include <map>
#include <mutex>
#include <atomic>
#include <thread>
#include <unistd.h>
#include <iostream>
#include <functional>
#include "src/sysmod/device.h"
#include "src/sysmod/clint/clint.h"
#include "src/transactors/axi_sw/axi.h"
#include "cvm/registry.hpp"
#include "cvm/plusargs.hpp"
#include "cvm/topology.hpp"
#include "transactor.h"

DECLARE_uint64(aclint_mtime_offset);
DECLARE_uint64(aclint_mtimecmp0_offset);
DECLARE_uint64(aclint_time_cfg_csr_addr);

// Define a core local interruptor (aClint) at the given address
// and for the given hart count.
class aclint : public device {
public:
  // No timer interrupt until software programs a compare; mirrored in aclint.sv.
  static constexpr uint64_t MTIMECMP_RESET = 0xffffffffffffffffULL;

  // Tick increment until the tracked CSR selects another; mirrored in aclint.sv.
  static constexpr uint8_t DEFAULT_TICK_INCR = 10;

  // Project-defined MMR listed in +aclint_mmr_json_path: storage only.
  struct mmr_t {
    std::string name;
    uint64_t value = 0;
    uint64_t wmask = ~uint64_t(0); // bits a write can change
    bool writable = true;          // false: a write answers DECERR
  };

  /// Define a aCLINT device at the given address for the given hart count.
  /// Range of addresses reserved is: [addr, addr + size - 1]
  /// axiMstLoc / ctimeAddr are used to broadcast mtime to the core CTIME MMR
  aclint(const std::string& tag, uint64_t addr, uint64_t size, unsigned hartCount,
         cvm::topology::loc_t loc,
         cvm::topology::loc_t axiMstLoc = {}, uint64_t ctimeAddr = 0);

  virtual ~aclint();

  // A hart's CSR write, from retire or a hardware update; only the CSR at
  // +aclint_time_cfg_csr_addr changes the sync mode or the tick increment.
  void trackCsrWrite(unsigned hart, uint64_t addr, uint64_t mask, uint64_t data);

  // Number of harts, from hart 0, that take the CTIME write of a broadcast.
  void setBroadcastHarts(unsigned harts) { broadcastHarts_ = harts < hartCount_ ? harts : hartCount_; }

  // Copy n bytes from the given integer, x, to the data iterator
  // following little endian convention. If n is larger than the size
  // of x, then copy zero bytes after copying the bytes of x.
  template <typename INT>
  void serializeInt(INT x, size_t n, data_t& data) {
    for (unsigned i = 0; i < n; ++i, x >>= 8)
      data[i] = x & 0xff;
  }

  // Copy bytes from data iterator into the given integer following
  // lilttle endian convention.
  template <typename INT>
  void deserializeInt(const data_t& data, INT& x) {
    x = 0;
    for (unsigned i = 0; i < sizeof(x); ++i)
      x |= INT(data[i]) << i * 8;
  }

  // MMR read; an unmodelled register or access size answers DECERR.
  cvm::messenger::task<std::uint8_t> read(const read_t& r, data_t& data);

  // MMR write: mtimecmp updates the compare, mtime starts a time
  // synchronization. An unmodelled register or access size answers DECERR.
  cvm::messenger::task<std::uint8_t> write(const transactor::write_t& w);

  // Commit strobe started in SV.
  void syncPulse(uint64_t mtime, uint64_t target);

protected:
  // Broadcast mtime x to every hart's CTIME: the single-write mode writes x;
  // two-phase writes x+Y and arms the commit strobe for mtime x+Y-Z.
  void startSync(uint64_t x);

  // Write value to CTIME of harts 0..harts-1 and log each completion.
  void writeCtime(uint64_t value, unsigned harts);

  void loadMmrs(const std::string& path);

  // timeCompare_ index of the register at offset, or -1.
  int mtimecmpIndex(uint64_t offset) const;

private:
  unsigned hartCount_ = 1;
  unsigned broadcastHarts_ = 1; // Harts 0..n-1 take the CTIME write.
  unsigned numHartCmp_ = 1;     // per-hart compare registers, populated or not
  bool sharedCmp_ = false;      // one more mtimecmp register, not tied to a hart: storage only

  std::vector<uint32_t> soft_;        // Software interrupt: one per hart.
  std::vector<uint64_t> timeCompare_; // mtimecmp mirror (MMR reads): per-hart registers, then the shared register.
  std::map<uint64_t, mmr_t> mmrs_;    // keyed by offset from the device base

  cvm::topology::loc_t svLoc_;     // aclint_model location: its registered scope holds the DPI exports.
  cvm::topology::loc_t axiMstLoc_; // AXI master used for time broadcast.
  uint64_t ctimeAddr_ = 0;         // Hart 0 CTIME MMR address (0 = broadcast disabled).
  cvm::messenger::pool<transactor::write_response_t>::channel_info writeRespChannel_{};
  unsigned ctimeWrOutstanding_ = 0;

  bool localSync_ = false;               // two-phase sync selected by the tracked CSR
  uint8_t tickIncr_ = DEFAULT_TICK_INCR; // mtime increment per reference edge
  std::vector<uint64_t> timeCfgCsr_;     // per-hart shadow of the tracked CSR

  std::mutex mutex_;
};
