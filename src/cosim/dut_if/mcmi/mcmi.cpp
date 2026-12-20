// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

#include "mcmi.h"
#include "rv_tester_plusargs.h"
#include "cvm/plusargs.hpp"
#include "cvm/bitmanip.hpp"
#include "cvm/registry.hpp"
#include "whisper_client.h"
#include "src/transactors/axi_sw/axi.h"
#include "rvfi_plusargs.h"
#include "bridge_plusargs.h"
#include <bitset>
#include <vector>
#include <algorithm>
#include <cassert>

DEFINE_bool(mcm, true, "Enable mcm");

static constexpr uint64_t RVFI_PATCH_MODE = 0x4;

mcmi::mcmi(cvm::topology::loc_t loc, unsigned id, std::shared_ptr<bridge> bridge)
    : log("h" + std::to_string(id) + "_dut_mcmi.log"), loc_(loc), id_(id), bridge_(bridge) {

  cvm::log(cvm::MEDIUM, "[MCMI loc {} id{}] Constructing mcm...\n", loc_, id_);
}

void mcmi::configure() {

  connect<
      rv_tester_transactions::cosim::m_reset<>,
      rv_tester_transactions::cosim::m_trap<>,
      rv_tester_transactions::cosim::m_rvfi<>,
      rv_tester_transactions::cosim::m_mcmi_read<>,
      rv_tester_transactions::cosim::m_mcmi_insert<>,
      rv_tester_transactions::cosim::m_mcmi_write<>,
      rv_tester_transactions::cosim::m_mcmi_bypass<>,
      rv_tester_transactions::cosim::m_mcmi_ifetch_req<>,
      rv_tester_transactions::cosim::m_mcmi_ifetch_resp<>,
      rv_tester_transactions::cosim::m_mcmi_ievict<>,
      rv_tester_transactions::cosim::m_mcmi_decode<>,
      rv_tester_transactions::cosim::m_mcmi_devict<>,
      rv_tester_transactions::cosim::m_mcmi_flush<>,
      rv_tester_transactions::cosim::m_mcmi_writeback<>,
      rv_tester_transactions::cosim::m_mcmi_dfetch<>,
      rv_tester_transactions::cosim::m_drain<>,
      bridge::error_loc>(loc_);

  connect<rv_tester::terminate_called_mem_checks>(cvm::topology::get_from_type("PLATFORM", 0));

  // Reported once: an unusable layout otherwise disables the bracket without any trace.
  if (id_ == 0)
    cvm::log(cvm::MEDIUM, "[mcmi] IMSIC bypass bracketing {}\n",
             imsic_layout_valid() ? "active" : "inactive: the address map has no usable IMSIC layout");
}

mcmi::~mcmi() {
}

void mcmi::check() {
  // Check implementation if needed
}

void mcmi::process(const rv_tester_transactions::cosim::m_reset<>& m_reset) {

  if (loc_ != m_reset.location)
    return;

  in_reset_ = false;
  amo_reads_.clear();
  cvm::log(cvm::MEDIUM, "[mcmi] reset\n");
}

void mcmi::process(const rv_tester_transactions::cosim::m_trap<>& m_trap) {

  if (in_reset_)
    return;

  if (loc_ != m_trap.location)
    return;

  if (m_trap.id == EXCP) {

    ecause_ = m_trap.cause & 0xff;
    if (FLAGS_cosim && ecause_ == 60) {
      cvm::log(cvm::HIGH, "Enter patch via exception\n");
      if (FLAGS_cosim)
        bridge_->set_patch_mode(ENTER_PATCH);
      if (patch_mode_ && patch_lo_tag_)
        close_patch_session();
      patch_mode_ = true;
      patch_mode_first_tag_ = patch_trigger_tag(m_trap.order, m_trap.pc_addr);
      patch_lo_tag_ = 0;
      patch_hi_tag_ = 0;
    } else if ((ecause_ == CUSTOM_VEC_CMODE) || (ecause_ == CUSTOM_MC2_VEC_CMODE)) {
      if (!(vec_cmode_ && (m_trap.pc_addr == vec_cmode_pc_addr_))) {
        vec_cmode_ = true;                   // RVTOOLS-3265, RVTOOLS-3479: Adjust tag for conservative mode vector instructions
        vec_cmode_first_tag_ = m_trap.order; // Capture the tag and use it for all activity related to the vector instruction
        vec_cmode_pc_addr_ = m_trap.pc_addr;
      }
      // RVDE-24355: Store memory error for conservative mode vector instruction
      if (mem_error_) {
        vec_cmode_mem_errors_[vec_cmode_first_tag_] = true;
      }
    } else if (vec_cmode_ && (vec_cmode_tags_.find(m_trap.order) == vec_cmode_tags_.end())) {
      vec_cmode_tags_.emplace(m_trap.order, vec_cmode_first_tag_); // Capture the tag of any exceptions that happen in the shadow of conservative mode
    }
  }
}

void mcmi::process(const rv_tester_transactions::cosim::m_rvfi<>& m_rvfi) {

  if (in_reset_)
    return;

  if (loc_ != m_rvfi.location)
    return;

  if (m_rvfi.set_pmode) { // when we enter patch mode via ucode
    patch_mode_ = true;
    if (!patch_mode_first_tag_)
      patch_mode_first_tag_ = patch_trigger_tag(m_rvfi.order, m_rvfi.pc_rdata);
  }
  if (patch_mode_) {
    if (!patch_mode_first_tag_)
      patch_mode_first_tag_ = patch_trigger_tag(m_rvfi.order, m_rvfi.pc_rdata);
    if (m_rvfi.mode == RVFI_PATCH_MODE) {
      if (!patch_lo_tag_ || m_rvfi.order < patch_lo_tag_)
        patch_lo_tag_ = m_rvfi.order;
      if (m_rvfi.order > patch_hi_tag_)
        patch_hi_tag_ = m_rvfi.order;
    }
  }
  if (m_rvfi.clr_pmode || (patch_mode_ && patch_lo_tag_ && m_rvfi.mode != RVFI_PATCH_MODE))
    close_patch_session();

  if (vec_cmode_ && vec_cmode_tags_.find(m_rvfi.order) == vec_cmode_tags_.end())
    vec_cmode_tags_.emplace(m_rvfi.order, vec_cmode_first_tag_);

  resolve_amo_read_at_retire(m_rvfi);

  if (!m_rvfi.last_uop)
    return;

  // RVDE-17736: Close the ncio fetch window at instruction boundaries.
  // ncio bytes are volatile, so any line fetched in a prior window but not
  // re-fetched in the current one must be evicted from whisper's snapshot.
  // Using branch_tag change as the marker that the previous fetch stops
  // supplying instruction bytes and a fresh non-speculative fetch is needed.
  if ((!ncio_fetches_.empty()) || ncio_mem_transition_) {
    if (m_rvfi.branch_tag != prev_branch_tag_) {
      process_ncio_fetches(m_rvfi);
    }
    active_ncio_fetches_.clear();
    ncio_mem_transition_ = false;
  }
  prev_branch_tag_ = m_rvfi.branch_tag;

  // Trap records do not end the vector instruction; rvfi keeps its cmode state across them too,
  // so both sides derive the same patch trigger tag.
  if (!m_rvfi.trap)
    vec_cmode_ = false;

  // RVDE-24355: Clean up conservative mode memory errors when vec_cmode_ is cleared
  if (!vec_cmode_ && !vec_cmode_mem_errors_.empty()) {
    cvm::log(cvm::HIGH, "[RVDE-24355] Clearing vector conservative mode memory errors\n");
    vec_cmode_mem_errors_.clear();
  }
}

void mcmi::process(const rv_tester_transactions::cosim::m_mcmi_read<>& m_mcmi_read) {
  if (in_reset_)
    return;

  if (patch_access(m_mcmi_read.addr))
    return;

  mem_t m;
  bool cacheable = (m_mcmi_read.attr & 0x1000) == 0x1000;
  m.valid = true;
  m.hart = m_mcmi_read.hart;
  m.cycle = m_mcmi_read.cycle;
  m.opcode = m_mcmi_read.opcode;
  m.tag = remap_patch_tag(m_mcmi_read.order);
  m.pa = m_mcmi_read.addr;
  m.size = std::popcount(m_mcmi_read.mask);
  m.data = m_mcmi_read.data;
  m.data_vec = m_mcmi_read.data_vec;
  m.amo = m_mcmi_read.amo;
  m.amo_op = m_mcmi_read.amo_op;
  m.v_ext = m_mcmi_read.v_ext;
  m.field = m_mcmi_read.field;
  m.elem_idx = m_mcmi_read.elem_idx;
  m.splat = m_mcmi_read.splat;
  uint8_t elemsize = m_mcmi_read.elem_size;

  // Handle SC
  // If read before bypass, store pass/fail result
  // If bypass before read, check pass/fail result and send/don't send bypass
  if (m.amo && m.amo_op == SC) {
    if (sc_bypass_.find(m.tag) == sc_bypass_.end()) {
      sc_result_.emplace(m.tag, m);
    } else {
      if (!sc_failed(sc_bypass_.at(m.tag))) {
        bridge_->process_dut_mcm_bypass(m.hart, sc_bypass_.at(m.tag), bypass_pokes_cache(sc_bypass_.at(m.tag)));
        sc_bypass_.erase(m.tag);
      }
    }
    return;
  }

  std::bitset<256> data_vec = m.data_vec;

  process_memory_access(
      m_mcmi_read.addr,
      m_mcmi_read.mask,
      m_mcmi_read.data_vec,
      [&]() {
        process_read_single_consecutive(m, m_mcmi_read, data_vec, elemsize, cacheable);
      },
      [&](uint64_t start_addr, size_t size, const std::bitset<256>& data_vec, const std::string& hex_string) {
        process_read_split_range(m, m_mcmi_read, start_addr, size, data_vec, hex_string, elemsize, cacheable);
      });
  if (m.amo && m.amo_op != LR && FLAGS_emulate_amo_arithmetic) {
    process_amo(m);
  }
}

// Helper function to convert a hex string into a bitset
std::bitset<256> mcmi::stringToBitset(const std::string& hexString) {
  std::bitset<256> bits;
  size_t len = hexString.length();
  for (size_t i = 0; i < len; ++i) {
    int hexDigit = (hexString[len - 1 - i] >= '0' && hexString[len - 1 - i] <= '9')
                       ? hexString[len - 1 - i] - '0'
                       : hexString[len - 1 - i] - 'a' + 10;
    for (int j = 3; j >= 0; --j) {
      bits[(i * 4) + j] = (hexDigit >> j) & 1;
    }
  }
  return bits;
}

void mcmi::process_read_single_consecutive(mem_t& m, const rv_tester_transactions::cosim::m_mcmi_read<>& m_mcmi_read,
                                           const std::bitset<256>& data_vec, uint8_t elemsize, bool cacheable) {
  if (m_mcmi_read.v_ext & m_mcmi_read.splat) {
    uint16_t total_elements;
    uint64_t numones = std::popcount(m_mcmi_read.mask);
    if (numones / elemsize) {
      total_elements = numones / elemsize;
      m.size = elemsize;
    } else {
      total_elements = 1;
      m.size = numones;
    }
    for (int i = 0; i < total_elements; i++) {
      uint64_t value = 0;
      // Extract the bits for the current element
      for (size_t j = 0; j < elemsize * 8; ++j) {
        size_t bit_index = i * elemsize * 8 + j;
        if (bit_index >= data_vec.size())
          break; // Avoid overflow
        if (data_vec[bit_index]) {
          value |= (1ULL << j);
        }
      }
      m.data_vec = value;
      m.elem_idx = m_mcmi_read.elem_idx + i;
      bridge_->process_dut_mcm_read(m_mcmi_read.hart, m, cacheable);
    }
  } else {
    m.data_vec = extract_bits_as_bitset(m.data_vec, m.size * 8, 0);
    bridge_->process_dut_mcm_read(m_mcmi_read.hart, m, cacheable);
  }
}

void mcmi::process_read_split_range(mem_t& m, const rv_tester_transactions::cosim::m_mcmi_read<>& m_mcmi_read,
                                    uint64_t start_addr, size_t size, const std::bitset<256>& data_vec,
                                    const std::string& hex_string, uint8_t elemsize, bool cacheable) {
  if (m_mcmi_read.v_ext & m_mcmi_read.splat) {
    uint16_t total_elements;
    if (size / elemsize) {
      total_elements = size / elemsize;
      m.size = elemsize;
    } else {
      total_elements = 1;
      m.size = size;
    }
    m.pa = m_mcmi_read.addr;
    for (int i = 0; i < total_elements; i++) {
      size_t start, end;
      if (size / elemsize) {
        start = hex_string.size() - (i + 1) * 2 * elemsize;
        end = hex_string.size() - i * 2 * elemsize;
      } else {
        start = 0;
        end = hex_string.size();
      }
      std::bitset<256> value = stringToBitset(hex_string.substr(start, end - start));
      m.data_vec = value;
      m.elem_idx = ((start_addr - m_mcmi_read.addr) / elemsize) + m_mcmi_read.elem_idx + i;
      bridge_->process_dut_mcm_read(m_mcmi_read.hart, m, cacheable);
    }
  } else {
    m.pa = start_addr;
    m.size = size;
    m.data_vec = data_vec;
    m.elem_idx = ((start_addr - m_mcmi_read.addr) / elemsize) + m_mcmi_read.elem_idx;
    bridge_->process_dut_mcm_read(m_mcmi_read.hart, m, cacheable);
  }
}

void mcmi::process(const rv_tester_transactions::cosim::m_mcmi_insert<>& m_mcmi_insert) {
  if (in_reset_)
    return;

  if (patch_access(m_mcmi_insert.addr))
    return;

  mem_t m;
  m.valid = true;
  m.tag = remap_patch_tag(m_mcmi_insert.order);
  m.cycle = m_mcmi_insert.cycle;
  m.v_ext = m_mcmi_insert.v_ext;
  m.elem_idx = m_mcmi_insert.elem_idx;

  process_memory_access(
      m_mcmi_insert.addr,
      m_mcmi_insert.mask,
      m_mcmi_insert.data_vec,
      [&]() {
        // Single consecutive access
        m.pa = m_mcmi_insert.addr;
        m.size = std::popcount(m_mcmi_insert.mask);
        m.data = m_mcmi_insert.data;
        m.data_vec = m_mcmi_insert.data_vec;
        bridge_->process_dut_mcm_insert(m_mcmi_insert.hart, m);
      },
      [&](uint64_t start_addr, size_t size, const std::bitset<256>& data_vec, const std::string&) {
        // Split access
        m.pa = start_addr;
        m.size = size;
        m.data_vec = data_vec;
        bridge_->process_dut_mcm_insert(m_mcmi_insert.hart, m);
      });
}

bool mcmi::bypass_pokes_cache(const mem_t& m) {
  return m.attr == 0x1000 && m.size != 0;
}

// The IMSIC core field is the logical hart, which is the cosim instance index
// in the cluster testbench. Any other mapping yields null and no bracket.
cvm::topology::loc_t mcmi::imsic_bypass_destination(const imsic_file_target_t& target) const {
  const uint32_t nharts = cvm::topology::attr(cvm::topology::get_from_type("PLATFORM", 0), "NHARTS").second;
  if (target.core_id >= nharts)
    return cvm::topology::null;
  return cvm::topology::get_from_hierarchy("TOP.PLATFORM.COSIM", target.core_id);
}

void mcmi::issue_bypass(hart_id_t hart, mem_t& m) {
  const auto target = decode_imsic_addr(m.pa, FLAGS_pa_mask);
  if (!target) {
    bridge_->process_dut_mcm_bypass(hart, m, bypass_pokes_cache(m));
    return;
  }

  const auto destination = imsic_bypass_destination(*target);
  if (destination == cvm::topology::null) {
    // Logged below ERROR so that a map configured for more harts than are
    // instanced is not reported as a defect.
    ++imsic_bypass_unrouted_count_;
    cvm::log(cvm::MEDIUM, "[mcmi] IMSIC bypass not bracketed, destination hart has no cosim instance: cycle={} hart={} pa={:#x}\n",
             m.cycle, target->core_id, m.pa);
    bridge_->process_dut_mcm_bypass(hart, m, bypass_pokes_cache(m));
    return;
  }

  cvm::log(cvm::MEDIUM, "[mcmi] IMSIC bypass bracketed: cycle={} pa={:#x} destination hart={} file={}\n",
           m.cycle, m.pa, target->core_id, target->machine ? "M" : "S");
  // The destination bridge snapshots its interrupt state around the poke, so
  // the bracket relies on the immediate dispatch of messenger.signal.
  cvm::registry::messenger.signal(destination, bridge::imsic_bypass_bracket{bridge::imsic_bypass_bracket::phase_e::capture, m.cycle});
  bridge_->process_dut_mcm_bypass(hart, m, bypass_pokes_cache(m));
  cvm::registry::messenger.signal(destination, bridge::imsic_bypass_bracket{bridge::imsic_bypass_bracket::phase_e::evaluate, m.cycle});
}

void mcmi::process(const rv_tester_transactions::cosim::m_mcmi_bypass<>& m_mcmi_bypass) {
  if (terminated_ || in_reset_)
    return;

  if (patch_access(m_mcmi_bypass.addr))
    return;

  mem_t m;
  m.valid = true;
  m.tag = remap_patch_tag(m_mcmi_bypass.order);
  m.hart = m_mcmi_bypass.hart;
  m.cycle = m_mcmi_bypass.cycle;
  m.v_ext = m_mcmi_bypass.v_ext;
  m.elem_idx = m_mcmi_bypass.elem_idx;
  m.amo = m_mcmi_bypass.amo;
  m.amo_op = m_mcmi_bypass.amo_op;
  m.attr = m_mcmi_bypass.attr;
  m.error = m_mcmi_bypass.error;

  process_memory_access(
      m_mcmi_bypass.addr,
      m_mcmi_bypass.mask,
      m_mcmi_bypass.data_vec,
      [&]() {
        // Single consecutive access
        m.pa = m_mcmi_bypass.addr;
        m.size = std::popcount(m_mcmi_bypass.mask);
        m.data = m_mcmi_bypass.data;
        m.data_vec = extract_bits_as_bitset(m_mcmi_bypass.data_vec, m.size * 8, 0);

        // Drop mbbypass on AMOCAS compare-fail; no architectural write occurs.
        if (m.amo && m.amo_op == AMOCAS && m_mcmi_bypass.amo_cas_fail) {
          cvm::log(cvm::HIGH, "[mcmi] AMOCAS compare failed - dropping bypass, no write issued (tag={}, pa={:#x})\n", m.tag, m.pa);
          return;
        }

        if (m.amo && m.amo_op != SC && FLAGS_emulate_amo_arithmetic) {
          amo_writes_.emplace(m.tag, m);
          return;
        }

        if (m.amo && m.amo_op == SC && sc_failed(m)) {
          sc_bypass_.emplace(m.tag, m);
          return;
        }
        issue_bypass(m_mcmi_bypass.hart, m);
      },
      [&](uint64_t start_addr, size_t size, const std::bitset<256>& data_vec, const std::string&) {
        // Split access
        m.pa = start_addr;
        m.size = size;
        m.data_vec = data_vec;
        m.v_ext = m_mcmi_bypass.v_ext;
        m.elem_idx = m_mcmi_bypass.elem_idx;
        issue_bypass(m_mcmi_bypass.hart, m);
      });
}

void mcmi::process(const rv_tester_transactions::cosim::m_mcmi_write<>& m_mcmi_write) {
  if (terminated_ || in_reset_)
    return;

  if (patch_access(m_mcmi_write.addr))
    return;

  mem_cl_t m;
  m.valid = true;
  m.cycle = m_mcmi_write.cycle;
  m.pa = m_mcmi_write.addr;
  m.mask = m_mcmi_write.mask;
  m.data = m_mcmi_write.data;
  m.error = m_mcmi_write.error;
  m.dropped = m_mcmi_write.error;

  if (check_axi_error(m.pa & ~0x3f)) {
    m.error = 1;
  }

  bridge_->process_dut_mcm_write(m_mcmi_write.hart, m);
}

void mcmi::process(const rv_tester_transactions::cosim::m_mcmi_ifetch_req<>& m_mcmi_ifetch_req) {
  if (terminated_ || in_reset_)
    return;

  mem_t m;
  m.valid = true;
  m.tag = m_mcmi_ifetch_req.order;
  m.pa = m_mcmi_ifetch_req.addr;
  m.attr = m_mcmi_ifetch_req.attr;

  ifetch_reqs_.emplace(m.tag, m);
}

void mcmi::process(const rv_tester_transactions::cosim::m_mcmi_ifetch_resp<>& m_mcmi_ifetch_resp) {
  if (terminated_ || in_reset_)
    return;

  if (ifetch_reqs_.find(m_mcmi_ifetch_resp.order) == ifetch_reqs_.end()) {
    cvm::log(cvm::ERROR, "[mcmi] Ifetch resp with no matching req - [id={}]\n", m_mcmi_ifetch_resp.order);
    return;
  }

  mem_t m;
  m = ifetch_reqs_.at(m_mcmi_ifetch_resp.order);
  m.cycle = m_mcmi_ifetch_resp.cycle;

  // RVDE-17736: Manage fetch/evict signaling for ncio region
  if (is_ncio(m.attr)) {
    auto it = std::find_if(ncio_fetches_.begin(), ncio_fetches_.end(), [&](const mem_t& fetch) { return fetch.pa == m.pa; });
    if (it == ncio_fetches_.end()) {
      // First fetch of this ncio line.
      bridge_->process_dut_mcm_ifetch(m_mcmi_ifetch_resp.hart, m);
      ncio_fetches_.emplace_back(m);
    } else {
      // Re-snapshot on every ncio re-fetch to observe stores drained mid-window (SMC).
      process(rv_tester_transactions::cosim::m_mcmi_ievict<>(loc_, m.cycle, m_mcmi_ifetch_resp.hart, it->pa));
      bridge_->process_dut_mcm_ifetch(m_mcmi_ifetch_resp.hart, m);
    }
    active_ncio_fetches_.emplace_back(m);
  } else {
    // Re-snapshot on every refill: silent evicts and VIPT alias sets both leave whisper stale.
    process(rv_tester_transactions::cosim::m_mcmi_ievict<>(loc_, m.cycle, m_mcmi_ifetch_resp.hart, m.pa));
    bridge_->process_dut_mcm_ifetch(m_mcmi_ifetch_resp.hart, m);
    if (!ncio_fetches_.empty()) {
      ncio_mem_transition_ = true;
    }
  }

  ifetch_reqs_.erase(m_mcmi_ifetch_resp.order);
}

void mcmi::process(const rv_tester_transactions::cosim::m_mcmi_ievict<>& m_mcmi_ievict) {
  if (terminated_ || in_reset_)
    return;

  if (patch_access(m_mcmi_ievict.addr))
    return;

  mem_t m;
  m.valid = true;
  m.cycle = m_mcmi_ievict.cycle;
  m.pa = m_mcmi_ievict.addr;

  bridge_->process_dut_mcm_ievict(m_mcmi_ievict.hart, m);
}

void mcmi::process(const rv_tester_transactions::cosim::m_mcmi_decode<>& m_mcmi_decode) {
  if (terminated_ || in_reset_)
    return;

  if (patch_fetch_access(m_mcmi_decode.addr))
    return;

  if (debug_fetch_access(m_mcmi_decode.addr))
    return;

  // A line-crossing 4B instruction arrives as two size-2 fragments sharing one
  // tag, so each fragment is just an independent call - no special casing here.
  const unsigned size = std::popcount(m_mcmi_decode.mask);

  cvm::log(cvm::FULL, "Remote Procedural Call to Whisper for mcm decode tag : {}, addr : {:#x}, size : {}\n",
           m_mcmi_decode.order, m_mcmi_decode.addr, size);

  bool valid = false;
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmDecodeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), m_mcmi_decode.hart, m_mcmi_decode.cycle, m_mcmi_decode.order, m_mcmi_decode.addr, size, valid) || !valid) && FLAGS_whisper_client_check) {
    cvm::log(cvm::ERROR, "Hart {}: Failed mcm decode for tag : {}, address : {:#x} , cycle : {}\n", m_mcmi_decode.hart, m_mcmi_decode.order, m_mcmi_decode.addr, m_mcmi_decode.cycle);
    return;
  }
}

void mcmi::process(const rv_tester_transactions::cosim::m_mcmi_devict<>& m_mcmi_devict) {
  if (terminated_ || in_reset_)
    return;

  cvm::log(cvm::FULL, "Remote Procedural Call to Whisper for mcm devict to addr : {:#x}\n", m_mcmi_devict.addr);
  bool valid = false;
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmDEvictRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), m_mcmi_devict.hart, m_mcmi_devict.cycle, m_mcmi_devict.addr, valid) || !valid) && FLAGS_whisper_client_check) {
    cvm::log(cvm::ERROR, "Hart {}: Failed mcm devict for address : {:#x} , cycle : {}\n", m_mcmi_devict.hart, m_mcmi_devict.addr, m_mcmi_devict.cycle);
    return;
  }
}

void mcmi::process(const rv_tester_transactions::cosim::m_mcmi_flush<>& m_mcmi_flush) {
  if (in_reset_)
    return;

  cvm::log(cvm::FULL, "Remote Procedural Calls to Whisper for mcm flush (combination of writeback + evict) to addr : {:#x}\n", m_mcmi_flush.addr);
  bool valid = false;

  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmDWritebackRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), m_mcmi_flush.hart, m_mcmi_flush.cycle, m_mcmi_flush.addr, valid) || !valid) && FLAGS_whisper_client_check) {
    cvm::log(cvm::HIGH, "Hart: {} No mcm dwriteback for cbo flush , since cacheline not present\n", m_mcmi_flush.hart);
    return;
  }

  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmDEvictRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), m_mcmi_flush.hart, m_mcmi_flush.cycle, m_mcmi_flush.addr, valid) || !valid) && FLAGS_whisper_client_check) {
    cvm::log(cvm::ERROR, "Hart {}: Failed cbo flush mcm devict for address : {:#x} , cycle : {}\n", m_mcmi_flush.hart, m_mcmi_flush.addr, m_mcmi_flush.cycle);
    return;
  }
}

void mcmi::process(const rv_tester_transactions::cosim::m_mcmi_writeback<>& m_mcmi_writeback) {
  if (in_reset_)
    return;

  cvm::log(cvm::FULL, "Remote Procedural Call to Whisper for mcm writeback [sv implementation] to addr : {:#x}, mask : {:#x}, retained : {}\n",
           m_mcmi_writeback.addr, m_mcmi_writeback.mask, m_mcmi_writeback.retained);

  bool valid = false;
  bool sent = false;
  auto whisper = cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0);
  if (m_mcmi_writeback.mask != 0) {
    std::vector<uint8_t> data(64);
    for (size_t i = 0; i < data.size(); ++i)
      data[i] = static_cast<uint8_t>(((m_mcmi_writeback.data >> (i * 8)) & std::bitset<512>(0xff)).to_ulong());
    sent = cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmDWritebackDataRPC>(
        whisper, 0, m_mcmi_writeback.cycle, m_mcmi_writeback.addr, data, m_mcmi_writeback.mask, bool(m_mcmi_writeback.retained), valid);
  } else {
    sent = cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmDWritebackRPC>(
        whisper, 0, m_mcmi_writeback.cycle, m_mcmi_writeback.addr, valid);
  }
  if ((!sent || !valid) && FLAGS_whisper_client_check) {
    cvm::log(cvm::ERROR, "Failed mcm dwriteback for address : {:#x} , cycle : {}\n", m_mcmi_writeback.addr, m_mcmi_writeback.cycle);
    return;
  }

  // valid = false;
  // if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmDEvictRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), 0, m_mcmi_writeback.cycle, m_mcmi_writeback.addr, valid) || !valid) && FLAGS_whisper_client_check) {
  //   cvm::log(cvm::ERROR, "Failed mcm devict after dwriteback for address : {:#x} , cycle : {}\n", m_mcmi_writeback.addr, m_mcmi_writeback.cycle);
  //   return;
  // }
}

void mcmi::process(const rv_tester_transactions::cosim::m_mcmi_dfetch<>& m_mcmi_dfetch) {
  if (in_reset_)
    return;

  cvm::log(cvm::FULL, "Remote Procedural Call to Whisper for mcm dfetch [sv implementation] to addr : {:#x}\n", m_mcmi_dfetch.addr);

  bool valid = false;
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmDFetchRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), 0, m_mcmi_dfetch.cycle, m_mcmi_dfetch.addr, valid) || !valid) && FLAGS_whisper_client_check) {
    cvm::log(cvm::ERROR, "Failed mcm dfetch for address : {:#x} , cycle : {}\n", m_mcmi_dfetch.addr, m_mcmi_dfetch.cycle);
    return;
  }
}

void mcmi::process_ncio_fetches(const rv_tester_transactions::cosim::m_rvfi<>& m_rvfi) {
  if (terminated_ || in_reset_)
    return;

  ncio_fetches_.erase(
      std::remove_if(ncio_fetches_.begin(), ncio_fetches_.end(), [&](const mem_t& fetch) {
        bool evict = std::find(active_ncio_fetches_.begin(), active_ncio_fetches_.end(), fetch) == active_ncio_fetches_.end();
        if (evict)
          process(rv_tester_transactions::cosim::m_mcmi_ievict<>(loc_, m_rvfi.cycle, m_rvfi.hart, fetch.pa));
        return evict;
      }),
      ncio_fetches_.end());
}

void mcmi::process(const rv_tester_transactions::cosim::m_drain<>&) {
  terminated_ = true;
  if (imsic_bypass_unrouted_count_)
    cvm::log(cvm::MEDIUM, "[mcmi id{}] IMSIC bypasses not bracketed: {}\n", id_, imsic_bypass_unrouted_count_);
}

void mcmi::process(const rv_tester::terminate_called_mem_checks&) {
  // Handle terminate called mem checks if needed
}

void mcmi::process(const bridge::error_loc&) {
  // Handle bridge error location if needed
}

void mcmi::close_patch_session() {
  if (patch_mode_first_tag_ && patch_lo_tag_) {
    patch_tag_ranges_.push_back({patch_mode_first_tag_, patch_lo_tag_, patch_hi_tag_});
    if (patch_tag_ranges_.size() > PATCH_TAG_RANGES_KEPT)
      patch_tag_ranges_.pop_front();
    cvm::log(cvm::HIGH, "[mcmi] patch session closed: trigger tag={}, patch tags=[{}, {}]\n",
             patch_mode_first_tag_, patch_lo_tag_, patch_hi_tag_);
  }
  patch_mode_ = false;
  patch_mode_first_tag_ = 0;
  patch_lo_tag_ = 0;
  patch_hi_tag_ = 0;
}

// Matches rvfi::patch_trigger_tag so patch-routine MCM events remap to the tag Whisper steps.
uint64_t mcmi::patch_trigger_tag(uint64_t order, uint64_t pc) const {
  if (FLAGS_vec_cmode_tag_override && vec_cmode_ && (pc == vec_cmode_pc_addr_))
    return vec_cmode_first_tag_;
  return order;
}

uint64_t mcmi::remap_patch_tag(uint64_t tag) {
  if (!FLAGS_patch_mode_tag_override)
    return tag;
  uint64_t trigger_tag = 0;
  if (patch_mode_ && patch_mode_first_tag_ && patch_lo_tag_ && tag >= patch_lo_tag_) {
    trigger_tag = patch_mode_first_tag_;
  } else {
    for (auto it = patch_tag_ranges_.rbegin(); it != patch_tag_ranges_.rend(); ++it) {
      if (tag >= it->lo_tag && tag <= it->hi_tag) {
        trigger_tag = it->trigger_tag;
        break;
      }
    }
  }
  if (!trigger_tag)
    return tag;
  cvm::log(cvm::HIGH, "[mcmi] patch-mode tag {} remapped to trigger tag {}\n", tag, trigger_tag);
  return trigger_tag;
}

bool mcmi::patch_access(uint64_t addr) {
  if (!patch_mode_)
    return false;

  if (addr >= patch_ram_lo && addr < patch_ram_hi)
    return true;

  uint64_t pcontrol0 = 0x42005040; //areddy
  for (int i = 0; i < 8; i++)      // do this for all cores0-8
    if (addr == (pcontrol0 + (i * 0x10000)))
      return true;
  return false;
}

// mdecode ONLY. patch_mode_ filters handler code wherever c_ptvec relocated it;
// the address window covers decodes before patch_mode_ latches. Kept separate
// from patch_access() so other MCM events are unaffected.
bool mcmi::patch_fetch_access(uint64_t addr) {
  if (patch_mode_)
    return true;
  return addr >= patch_ram_lo && addr < patch_ram_hi;
}

// mdecode ONLY. Drop DM-window decodes so whisper keeps the poked debug opcode.
bool mcmi::debug_fetch_access(uint64_t addr) {
  return addr >= debug_mem_lo && addr < debug_mem_hi;
}

bool mcmi::is_ncio(uint32_t mem_attr) {
  return ((mem_attr & 0x800) != 0) || ((mem_attr & 0x1000) == 0);
}

bool mcmi::is_noncoherent_icache(uint32_t mem_attr) {
  return (mem_attr & 0x80000000) != 0;
}

bool mcmi::check_axi_error(uint64_t addr) {
  // Check if the address is expected to have error response by calling AXI instances
  auto type = (FLAGS_vip && !FLAGS_vip_axi_dpi) ? "VIP_AXI" : "AXI";

  // Check all AXI instances
  for (const auto& loc : cvm::topology::get_from_type(type)) {
    uint64_t count = 0;
    if (cvm::registry::messenger.call<axi::check_error_rpc>(loc, addr, count) && count > 0) {
      cvm::log(cvm::HIGH, "[mcmi] check_axi_error: addr={:#x} has error response configured, count={}\n", addr, count);
      return true;
    }
  }

  // Check NCIO_AXI instances
  for (const auto& loc : cvm::topology::get_from_type("NCIO_AXI")) {
    uint64_t count = 0;
    if (cvm::registry::messenger.call<axi::check_error_rpc>(loc, addr, count) && count > 0) {
      cvm::log(cvm::HIGH, "[mcmi] check_axi_error: addr={:#x} has error response configured (NCIO_AXI), count={}\n", addr, count);
      return true;
    }
  }

  return false;
}

std::bitset<256> mcmi::extract_bits_as_bitset(const std::bitset<256>& bitset, size_t msb, size_t lsb) {
  std::bitset<256> result;

  size_t width = msb - lsb;
  for (size_t i = 0; i < width; ++i) {
    result[i] = bitset[lsb + i];
  }

  return result;
}

bool mcmi::sc_failed(mem_t& write) {
  if (sc_result_.find(write.tag) == sc_result_.end()) {
    return true;
  }

  mem_t m = sc_result_.at(write.tag);

  if (m.data == 0x0) {
    return false;
  }

  return true;
}

void mcmi::process_amo(mem_t& read) {

  if (amo_writes_.find(read.tag) == amo_writes_.end()) {
    if (read.amo_op == AMOCAS) {
      cvm::log(cvm::HIGH, "[mcmi] AMOCAS compare failed - no write issued (tag={}, loaded={:#x}, pa={:#x})\n",
               read.tag, read.data, read.pa);
      return;
    }
    amo_reads_.emplace(read.tag, read);
    return;
  }

  mem_t m = amo_writes_.at(read.tag);
  m.cycle = read.cycle;
  // AMOCAS bypass already carries the correct write value (rs2); no arithmetic needed.
  if (m.amo_op != AMOCAS)
    amo_modify_write_data(static_cast<amo_op>(m.amo_op), read.data, m.data, m.size);

  bridge_->process_dut_mcm_bypass(m.hart, m, bypass_pokes_cache(m));
  amo_writes_.erase(read.tag);
}

void mcmi::resolve_amo_read_at_retire(const rv_tester_transactions::cosim::m_rvfi<>& m_rvfi) {
  if (amo_reads_.empty())
    return;

  auto it = amo_reads_.find(remap_patch_tag(m_rvfi.order));
  if (it == amo_reads_.end())
    return;

  if (m_rvfi.trap) {
    cvm::log(cvm::HIGH, "[mcmi] AMO cancelled by exception - no bypass write expected (tag={}, cause={:#x}, pa={:#x})\n",
             it->first, m_rvfi.cause, it->second.pa);
    amo_reads_.erase(it);
    return;
  }

  if (!m_rvfi.last_uop)
    return;

  cvm::log(cvm::ERROR, "[mcmi] Amo read with no matching bypass write - inst tag={} retired without exception\n", it->first);
  amo_reads_.erase(it);
}

void mcmi::amo_modify_write_data(amo_op op, uint64_t& read_data, uint64_t& write_data, uint8_t size) {

  bool sign = (op == AMOADD) || (op == AMOSWAP) || (op == AMOMAX) || (op == AMOMIN);
  switch (size) {
  case 1:
    if (sign)
      amo_arithmetic<int8_t>(op, read_data, write_data, size);
    else
      amo_arithmetic<uint8_t>(op, read_data, write_data, size);
    break;
  case 2:
    if (sign)
      amo_arithmetic<int16_t>(op, read_data, write_data, size);
    else
      amo_arithmetic<uint16_t>(op, read_data, write_data, size);
    break;
  case 4:
    if (sign)
      amo_arithmetic<int32_t>(op, read_data, write_data, size);
    else
      amo_arithmetic<uint32_t>(op, read_data, write_data, size);
    break;
  case 8:
    if (sign)
      amo_arithmetic<int64_t>(op, read_data, write_data, size);
    else
      amo_arithmetic<uint64_t>(op, read_data, write_data, size);
    break;
  default:
    cvm::log(cvm::ERROR, "[mcmi] Invalid amo op size - [op={}, size={}]\n", amo_op_to_string.at(op), size);
    break;
  }
}

template <typename T>
void mcmi::amo_arithmetic(amo_op op, uint64_t& read_data, uint64_t& write_data, uint8_t size) {
  T read = 0, write = 0;

  read = T(read_data) & cvm::bitmanip::mask<T>(size * 8);
  write = T(write_data) & cvm::bitmanip::mask<T>(size * 8);

  T result = 0;

  switch (op) {
  case AMOADD:
    result = read + write;
    break;
  case AMOAND:
    result = read & write;
    break;
  case AMOOR:
    result = read | write;
    break;
  case AMOXOR:
    result = read ^ write;
    break;
  case AMOSWAP:
    result = write;
    break;
  case AMOMIN:
  case AMOMINU:
    result = std::min(read, write);
    break;
  case AMOMAX:
  case AMOMAXU:
    result = std::max(read, write);
    break;
  default:
    assert(false && "Error: [mcmi] Unknown amo operation");
    break;
  }

  write_data = uint64_t(uint64_t(result) & cvm::bitmanip::mask<uint64_t>(size * 8));
}
