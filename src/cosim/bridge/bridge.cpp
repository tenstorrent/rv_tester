// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

// vim: ft=c et ts=2 sw=0 sts

#include "bridge.h"
#include "cosim/utils/util.h"
#include "device_address_map/device_address_map.h"
#include "cvm/plusargs.hpp"
#include "cvm/registry.hpp"
#include "cvm/topology.hpp"
#include "cvm/random.hpp"
#include "src/cac_lib.h"
#include "htif/htif.h"
#include "whisper_decoder.h"
#include "rv_tester_plusargs.h"
#include "trickbox/interrupter.h"
#include "rvfi_plusargs.h"
#include "sysmod_plusargs.h"
#include "sysmod_params.hpp"
#include "eot_plusargs.h"
#include "whisper_client.h"
#include "csr_param.hpp"
using namespace CSR;

#include <cstring> // strlen
#include <sstream> // stringstream
#include <thread>  // std::this_thread::sleep_for
#include <chrono>  // std::chrono::seconds
#include <cstdlib> // system
#include <vector>
#include <fmt/format.h>
#include <random>
#include <regex>

DEFINE_bool(whisper_exec, true, "Enable rvfi instr processing...disable useful for measuring rvfi DPI performance");
DEFINE_bool(bridge_log, true, "Enable bridge logging");
DEFINE_bool(cosim_resynch, false, "Resynch whisper with dut state on every instruction");
DEFINE_string(cosim_resynch_instr, "", "List of instruction mnemonics to resynch whisper with dut state");
DEFINE_string(cosim_error_instr, "", "List of instruction mnemonics on which we should terminate with an error");
DEFINE_string(cosim_resynch_prev_instr, "", "List of instruction mnemonics to resynch whisper with dut state");
DEFINE_string(cosim_resynch_csr, "", "List of csr mnemonics to resynch whisper with dut state");
DEFINE_string(cosim_resynch_excp, "", "List of exception codes on which we should resynch whisper with dut state");
DEFINE_string(cosim_resynch_excp_addr, "", "List of exception codes on which we should resynch whisper with dut state only if address matches provided list. Format: 5:0x1000,9:0x2000-0x3000");
DEFINE_string(cosim_error_excp, "", "List of exception codes on which we should terminate with an error");
DEFINE_string(cosim_remap_opcode, "", "Map of old:new opcode remapping. Format: 0x12345678:0x87654321,0xabcd:0xdcba");
DEFINE_uint64(cosim_resynch_intr_x_csr_threshold, 1, "Evaluate check/defer mechanism for these many instructions post detection");
DEFINE_bool(poke_mip_timer, false, "Poke mip timer bits to handle timer interrupts instead of poking time csr");
DEFINE_bool(mip_resynch, true, "Resynch whisper with dut state on mip mismatch condition");
DEFINE_uint64(mip_resynch_threshold, 256, "Resynch whisper with dut state on mip mismatch if within threshold number of instructions");
DEFINE_bool(topi_resynch, true, "Resynch whisper with dut state on topi mismatch condition");
DEFINE_bool(topei_resynch, true, "Resynch whisper with dut state on topei mismatch condition");
DEFINE_bool(hw_ras_interrupt_resynch, true, "Resynch whisper with dut state for hw ras mismatch which can only be cleared from hardware source, LO PRI RAS, HI_PRI_RAS or BUSERR");

DEFINE_uint64(topei_claim_threshold, 1, "Replay claim process N times on topei mismatch condition to match DUT");
DEFINE_uint64(topei_claim_msi_window, 2, "Bridge cycle stamps (tester clock) ahead of the retire of a topei claim within which a delivered MSI can have followed the claim in the DUT");
DEFINE_bool(intr_timeout_resynch, false, "Ignore whisper timeout error condition");
DEFINE_uint32(intr_assert_timeout_resynch, 64, "async intr may take some get asserted in (DUT)mip, resynch within this many instructions");
DEFINE_uint32(dut_mip_resynch_age, 2, "a newly asserted interrupt may not show up in the MIP if the next instruction is CSRR MIP");
DEFINE_bool(fcvt_cracked, false, "Break fcvt instruction into uops");
DEFINE_bool(scalar_fp64_er, false, "Break scalar FP64 instructions into two uops");
DEFINE_bool(retire_ucode_trap, true, "DUT indicates retire on a trap after executing the ucode trap handler");
DEFINE_bool(pc_check, true, "Enable cosim checks on pc");
DEFINE_bool(priv_check, true, "Enable cosim checks on priv mode");
DEFINE_bool(insn_check, true, "Enable cosim checks on insn bytes");
DEFINE_bool(gpr_check, true, "Enable cosim checks on gprs");
DEFINE_bool(fpr_check, true, "Enable cosim checks on fprs");
DEFINE_bool(vec_check, true, "Enable cosim checks on vector regs");
DEFINE_bool(csr_rd_check, true, "Enable cosim checks on sw csr writes");
DEFINE_bool(csr_wr_check, true, "Enable cosim checks on hw csr writes");
DEFINE_bool(memattr_check, true, "Enable cosim checks on mem attributes");
DEFINE_bool(flags_check, true, "Enable cosim checks on fflags");
DEFINE_uint64(max_cycle, 10000000, "Max cycle limit to terminate the sim");
DEFINE_int32(debug_excp_mcause, 24, "MCAUSE value for debug exception");
DEFINE_bool(whisper_client_check, true, "Removing Whisper API client checks");
DEFINE_bool(mcm_restore_dropped_drain, true, "Keep whisper memory unchanged for a merge-buffer drain whose stores were dropped");
DEFINE_bool(hyp_save_restore_en, true, "Save/restore hypervisor masked CSRs on misa.H transition");
DEFINE_string(hyp_masked_csr, "", "CSRs saved/restored on misa.H transition with their misa.H masked fields. Format: addr:mask,addr:mask");
DEFINE_bool(translation_check, false, "Do VA-PA translation check");
DEFINE_bool(emulate_debug_mode, true, "Emulate debug mode by forcing whisper to be in sync with DUT");
DEFINE_bool(delay_satp_update, false, "Delay satp update till next sfence.vma");
DEFINE_bool(cov, false, "Enable Arch coverage");
DEFINE_string(archsample_lib_path, "", "Path to libarchsample.so");
DEFINE_bool(standalone, true, "Enable whisper standalone run at beginning of sim");
DEFINE_bool(csr_metrics, true, "Print the per-hart iss/dut CSR pass-metrics even when the run had no cosim mismatch; set 0 to print them only on a mismatch");
DEFINE_uint32(max_nmi_resynch_age, 4, "Max age for a pending NMI to be deferred from poking to whisper esp. for newly asserted NMI which DUT is yet to acknowledge");
DEFINE_uint32(max_pend_intr_age, 392, "Retires allowed after the DUT mip shows a pending interrupt before it must be taken: the retire queue first drains everything older than OldestSpec, which can lead retire by the full ROB (384) plus the retire group that holds it (8)");
DEFINE_bool(preload, false, "Whisper preload");

DEFINE_int32(mcmi_poke_enables, 0, "MCM interface poke enables");
DEFINE_bool(psc_compare_only, true, "Peridoic COSIM will only compare current register states preload");
DEFINE_uint64(bridge_debug_cycle, 0, "enabled C debug messages at clock=<n>");
DEFINE_uint64(cosim_period, 0, "COSIM periodic mode enable");
DEFINE_uint64(bridge_cvm_debug_cycle, 0, "Turn on CVM debug at clock=<n>");

#define log \
  #error "Don't use cvm::log, use print() instead. This will cause errors to be reported to rvfi and stop further cosim checking."

static std::vector<uint64_t> create_dword_vec(const std::bitset<256>& input) {
  // Calculate the number of 8-byte chunks needed for the 256-bit input
  size_t num_chunks = (256 + 63) / 64; // Round up division

  // Create a vector to store the chunks
  std::vector<uint64_t> dword_vec(num_chunks);

  // Convert and store each chunk of 64 bits (8 bytes)
  for (size_t i = 0; i < num_chunks; ++i) {
    uint64_t chunk = 0;
    for (size_t j = 0; j < 64; ++j) {
      size_t bit_index = i * 64 + j;
      if (bit_index < 256 && input[bit_index]) {
        chunk |= (uint64_t(1) << j);
      }
    }
    dword_vec[i] = chunk;
  }

  return dword_vec;
}

// Constructor
bridge::bridge(int num_harts, int xlen, int vlen, cvm::topology::loc_t loc, unsigned id)
    : sc_slice_base_([]() { uint32_t cluster_id = 0; return generate_sc_device_addr(cluster_id) + 0x8; }()),
      bridge_log_("h" + std::to_string(id) + "_bridge.log"),
      loc_(loc),
      id_(id),
      num_harts_(num_harts),
      xlen_(xlen),
      vlen_(vlen),
      cac_(CacCore(num_harts)),
      csr_cac_(CacCore(num_harts)) {

  flags_bridge_log_ = FLAGS_bridge_log;
  if (FLAGS_cosim_period > 0) {
    print(cvm::MEDIUM, "[RVFI loc {} id{}] COSIM periodic-state-check mode enabled\n", loc_, id_);
    if (FLAGS_cosim_resynch) {
      error("COSIM periodic-state-check mode enabled with cosim_resynch=1\n");
    }
    if (FLAGS_cosim_resynch_instr != "") {
      error("COSIM periodic-state-check mode enabled with cosim_resynch_instr being used\n");
    }
    //if (FLAGS_mcm == 1) {
    //error("COSIM periodic-state-check mode enabled with mcm=1 .. not yet validated\n");
    //}
  }

  // Reset value
  hw_mip_age_ = FLAGS_mip_resynch_threshold;

  cosim_resynch_csr_defaults = {

      //"htval","mtval2", // RVDE-10043
      //"mtinst","htinst", // RVDE-10005
      "sstatus",
      "mstatus",
      "hstatus",
      "mie",
      "hie",
      "vsie",
      "sie",   // RVDE-11840
      "vxsat", // Vectors RVDE-17338
      "vcsr",  // Vectors RVDE-17338
      "vxrm",  // Vectors RVDE-17338
      "srmcfg",
      "tselect",
      "tdata1",
      "tdata2",
      "tdata3",
      "mcontext",
      "tinfo", // Unimplemented: RVDE-7518, RVTOOLS-3124
      "fflags",
      "fcsr", // Unimplemented
      "menvcfg",
      "senvcfg",
      "henvcfg", // FIXME: pointer masking change
      "pma",
      "pmp",   // FIXME: Performant NC change
      "vtype", // Permanent: Vector vtype will not be implemented
      "mip",
      "mvip",
      "hip",
      "hgeip",
      "vsip",
      "hvip",
      "sip",
      "mireg",
      "sireg",
      "vsireg",
      "mtopei",
      "stopei",
      "vstopei", // Permanent: Interrupts
      "mtopi",
      "stopi",
      "vstopi", // RVTOOLS-3189
      "hpmcounter",
      "mcycle",
      "minstret",
      "minstreth", // Permanent: PMC events
      "dcsr",
      "dpc",
      "dscratch0",
      "dscratch1", // Permanent: Debug events
      "sstateen0",
      "sstateen1",
      "sstateen2",
      "sstateen3",
      "hstateen0",
      "hstateen1",
      "hstateen2",
      "hstateen3", // Smstateen CSRs
      "seed",
      "mhpmevent", // TODO: re-enable when RVDE-22160 is fixed, mhpmeventx.OF bit is implicitly udpated in ms
      "scountovf",
  };

  std::istringstream iss(FLAGS_cosim_resynch_csr);
  std::string token;
  while (std::getline(iss, token, ',')) {
    cosim_resynch_csr_defaults.push_back(token);
  }
  previous_cycle_ = 0;
  auto platform = cvm::topology::get_from_type("PLATFORM", 0);
  if (FLAGS_imsic_intr == "random") {
    FLAGS_max_cycle = 2 * FLAGS_max_cycle;
    print(cvm::LOW, "Doubling max_cycles for sim run to {}\n", FLAGS_max_cycle);
  }
  uint64_t nharts = cvm::topology::attr(platform, "NHARTS").second;

  if ((FLAGS_max_stall_cycle < (FLAGS_max_stall_cycle_base + (nharts - 1) * FLAGS_max_stall_cycle_per_core_increment)) && (FLAGS_max_stall_cycle != 0)) {
    FLAGS_max_stall_cycle = (FLAGS_max_stall_cycle_base + (nharts - 1) * FLAGS_max_stall_cycle_per_core_increment);
    print(cvm::LOW, "Overwriting max_stall_cycle to {} cycles\n", FLAGS_max_stall_cycle);
  }
  if ((FLAGS_max_cycle < static_cast<gflags::uint64>(FLAGS_max_cycle_base + (nharts - 1) * FLAGS_max_cycle_per_core_increment)) && (FLAGS_max_cycle != 0) && (nharts != 1)) {
    FLAGS_max_cycle = (FLAGS_max_cycle_base + (nharts - 1) * FLAGS_max_cycle_per_core_increment);
    print(cvm::LOW, "Overwriting max_cycle to {} cycles\n", FLAGS_max_cycle);
  }
  if ((FLAGS_max_instr < static_cast<gflags::uint64>(FLAGS_max_instr_base + (nharts - 1) * FLAGS_max_instr_per_core_increment)) && (FLAGS_max_instr != 0) && (FLAGS_eot != "max_instr") && (nharts != 1)) {
    FLAGS_max_instr = (FLAGS_max_instr_base + (nharts - 1) * FLAGS_max_instr_per_core_increment);
    print(cvm::LOW, "Overwriting max_instr to {} cycles\n", FLAGS_max_instr);
  }

  FLAGS_metrics = FLAGS_monitor & FLAGS_metrics;
}

void bridge::configure() {
  auto platform = cvm::topology::get_from_type("PLATFORM", 0);
  cvm::registry::messenger.connect<rv_tester::terminate_called_mem_checks>(platform, [this](const auto& v) { return this->process(v); });

  uint64_t nharts = cvm::topology::attr(platform, "NHARTS").second;
  for (uint64_t i = 0; i < nharts; i++) {
    int unsigned location = cvm::topology::get_from_type("CORE", i);
    cvm::registry::messenger.connect<uint64_t>(location, [this](const auto& payload) { return this->store_cbo_inv_addr(payload); });
  }
}

// Destructor
bridge::~bridge() {}

void bridge::reset(bool rebuild_whisper) {
  auto& memmap_ = memmap::instance();
  if (!memmap::instance().parsed()) {
    error("Getting Memmap failed");
    return;
  }
  if (auto* entry = memmap_.find("sep_entropy_fifo")) {
    sep_base_ = entry->base;
    sep_end_ = entry->end;
  }
  if (auto* entry = memmap_.find("maplic")) {
    maplic_base_ = entry->base;
    maplic_end_ = entry->end;
  }
  if (auto* entry = memmap_.find("saplic")) {
    saplic_base_ = entry->base;
    saplic_end_ = entry->end;
  }

  // Construct whisper for cosim API calls
  // API called "connect" due to legacy usage of whisper client/server connection made using sockets
  if (((id_ == 0) || rebuild_whisper) && cvm::registry::messenger.call<whisperClient<uint64_t>::whisperConnectRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0)) != 0) {
    error("Hart {}: Failed whisper_connect\n", id_);
    return;
  }

  // Configure CAC with sane defaults
  cac_.Reset();
  assert(cac_.SetVlen(vlen_));
  csr_init();
  // The MSI of an interrupt-file write in flight at a reset is not reported.
  imsic_guest_bypass_pending_.fill(0);
  imsic_guest_bypass_held_.fill(std::bitset<64>{});
  imsic_msi_ahead_.clear();
  imsic_file_bypass_.clear();
  imsic_bypass_held_mip_.reset();
  imsic_file_msi_.clear();
  imsic_claim_order_.clear();
  imsic_claimed_identity_.clear();

  // Parse plusargs and store in containers
  cosim_resynch_excp_addr_ = parser::parse_input(FLAGS_cosim_resynch_excp_addr, parser::type_tag<parser::pair_map<uint64_t, uint64_t>>{});
  cosim_resynch_excp_ = parser::parse_input(FLAGS_cosim_resynch_excp, parser::type_tag<parser::vector<uint64_t>>{});
  cosim_error_excp_ = parser::parse_input(FLAGS_cosim_error_excp, parser::type_tag<parser::vector<uint64_t>>{});
  cosim_error_instr_ = parser::parse_input(FLAGS_cosim_error_instr, parser::type_tag<parser::vector<std::string>>{});

  // Only parse and enable opcode remapping if the plusarg is non-empty
  if (!FLAGS_cosim_remap_opcode.empty()) {
    cosim_remap_opcode_ = parser::parse_input(FLAGS_cosim_remap_opcode, parser::type_tag<parser::map<uint32_t, uint32_t>>{});
    cosim_remap_opcode_enabled_ = true;
  }
  hypervisor_mask_map_.clear();
  for (const auto& [addr, field_mask] : parser::parse_input(FLAGS_hyp_masked_csr, parser::type_tag<parser::map<uint64_t, uint64_t>>{}))
    hypervisor_mask_map_[addr] = field_mask;
}

void bridge::store_cbo_inv_addr(const uint64_t& payload) {
  curr_cbo_inv_addr_ = payload;
  print(cvm::FULL, "CBO INVAL ADDRESS from CBO_inval_monitor : {:#x}\n", curr_cbo_inv_addr_);
}

void bridge::get_gp_reg(uint32_t reg, uint64_t& data) {
  if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekGprRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), id_, reg, data)) {
    error("Hart {}: Failed to peek GP {}\n", id_, reg);
  }
}
void bridge::get_fp_reg(uint32_t reg, uint64_t& data) {
  if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekFprRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), id_, reg, data)) {
    error("Hart {}: Failed to peek FP {}\n", id_, reg);
  }
}

void bridge::get_vec_reg(uint32_t reg, std::array<std::uint8_t, 32>& data) {
  if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekVprRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), id_, reg, data)) {
    error("Hart {}: Failed to peek VEC {}\n", id_, reg);
  }
}

void bridge::csr_init() {
  bool valid;
  uint64_t data, mask, poke_mask, read_mask;
  for (const auto* csr : csr_map) {
    if (csr->reset_val != 0) {
      if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekCsrRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), id_, csr->address, data, mask, poke_mask, read_mask, valid)) && FLAGS_whisper_client_check)
        error("Hart {}: Failed to peek csr : {:#x} in csr_int()\n", id_, csr->address);
      uint64_t cac_mask = 0xffffffffffffffff;
      update_csr(id_, src_t::dut, csr->address, data, cac_mask);
      update_csr(id_, src_t::iss, csr->address, data, cac_mask);
      csr_cac_.Step(id_, false);
    }
  }
}

void bridge::poke_custom_hypervisor_fields(hart_id_t hart, uint64_t cycle, uint64_t addr, uint64_t field_mask, uint64_t field_value) {
  uint64_t iss_value = 0;
  peek_resource(hart, 'c', addr, iss_value);
  iss_value = (iss_value & ~field_mask) | (field_value & field_mask);
  poke_resource(hart, cycle, 'c', addr, iss_value);
  update_csr(hart, src_t::iss, addr, iss_value, field_mask, false, false);
  update_csr(hart, src_t::dut, addr, iss_value, field_mask, false, false);
  bridge_log(cvm::MEDIUM, "<{}> misa.H gated fields {:#x} of custom CSR {:#x} set to {:#x}, ISS: {:#x}\n", cycle, field_mask, addr, field_value & field_mask, iss_value);
}

void bridge::process_compare_gp_regs(hart_id_t hart, uint64_t cycle, const std::array<std::uint64_t, 32>& array) {
  if (!FLAGS_whisper_exec) {
    return;
  }
  for (int i = 0; i < 32; i++) {
    uint64_t data;
    pd_.gpr.emplace_back(true, i, array[i]);
    get_gp_reg(i, data);
    if (!FLAGS_psc_compare_only) {
      update_regs(hart, src_t::dut, resource_t::int_reg, i, {array[i]});
      update_regs(hart, src_t::iss, resource_t::int_reg, i, {data});
    } else {
      if (data != array[i]) {
        error("cycle={} hart={}: GP[{}] MISMATCH: DUT={:#x} ISS={:#x}\n", cycle, hart, i, array[i], data);
      }
    }
  }
  if (!FLAGS_psc_compare_only) {
    compare_dut_whisper_state(hart, pw_, pd_);
  } else {
    print(cvm::HIGH, "Hart {}:PSC GP compare only mode\n", hart);
  }
}
void bridge::process_compare_fp_regs(hart_id_t hart, uint64_t cycle, const std::array<std::uint64_t, 32>& array) {
  if (!FLAGS_whisper_exec) {
    return;
  }
  for (int i = 0; i < 32; i++) {
    uint64_t data;
    pd_.fpr.emplace_back(true, i, array[i]);
    get_fp_reg(i, data);

    if (!FLAGS_psc_compare_only) {
      update_regs(hart, src_t::dut, resource_t::fp_reg, i, {array[i]});
      update_regs(hart, src_t::iss, resource_t::fp_reg, i, {data});
    } else {
      if (data != array[i]) {
        error("cycle={} hart={}: FP[{}] MISMATCH: DUT={:#x} ISS={:#x}\n", cycle, hart, i, array[i], data);
      }
    }
  }
  if (!FLAGS_psc_compare_only) {
    compare_dut_whisper_state(hart, pw_, pd_);
  } else {
    print(cvm::HIGH, "Hart {}:PSC FP compare only mode\n", hart);
  }
}

void bridge::process_compare_vc_regs(hart_id_t hart, uint64_t cycle, const std::array<std::uint64_t, 32>& array) {
  std::array<std::bitset<256>, 32> data;
  for (int i = 0; i < 32; i++) {
    data[i] = array[i];
  }
  process_compare_vc_regs(hart, cycle, data);
}

void bridge::process_compare_vc_regs(hart_id_t hart, uint64_t cycle, const std::array<std::bitset<256>, 32>& array) {
  if (!FLAGS_whisper_exec || !FLAGS_vec_check) {
    return;
  }
  for (int i = 1; i < 32; i++) {
    std::array<std::uint8_t, 32> data8;
    std::vector<uint64_t> data64;
    std::vector<uint64_t> dut64;
    pd_.vr.emplace_back(true, i, array[i]);
    get_vec_reg(i, data8);
    for (int j = 0; j < 4; j++) {
      uint64_t q = 0;
      for (int k = 0; k < 8; k++) {
        q = q | uint64_t(data8[8 * j + k]) << (k * 8);
      }
      data64.push_back(q);
    }
    if (!FLAGS_psc_compare_only) {
      update_regs(hart, src_t::dut, resource_t::vec_reg, i, create_dword_vec(array[i]));
      update_regs(hart, src_t::iss, resource_t::vec_reg, i, std::move(data64));
    } else {
      dut64 = create_dword_vec(array[i]);
      for (int k = 0; k < 3; k++) {
        if (dut64[k] != data64[k]) {
          error("cycle={} hart={}: VEC[{}][{}:{}] mismatch: dut={:#x} iss={:#x}\n", cycle, hart, i, k * 32 + 31, k * 32, dut64[k], dut64[k]);
        }
      }
    }
  }
  if (!FLAGS_psc_compare_only) {
    compare_dut_whisper_state(hart, pw_, pd_);
  } else {
    print(cvm::HIGH, "Hart {}:PSC VEC compare only mode\n", hart);
  }
}

// DUT interface callback: Step Whisper
void bridge::process_steps(hart_id_t hart, uint32_t n_retire, uint64_t cycle, uint64_t steps, uint64_t skips, uint64_t final_steps) {

  print(cvm::HIGH, "process_steps:: hart={}, cycle={}, steps={}, skips={}, final_steps={}\n", hart, cycle, steps, skips, final_steps);

  psc_stepping_ = false;

  if (((skips >> 63) & 0x1) == 1) {
    skips = 0;
  }

  whisper_state_t w{
      .tag = pw_.tag,
      .time = pw_.time,
  };

  end_time_ = std::chrono::high_resolution_clock::now();
  if (first_call_ == false) {
  }
  if (first_call_) {
    start_of_test_ = end_time_;
  }

  previous_cycle_ = cycle;
  first_call_ = false;

  //----------------------------------------------------------------------
  // Process the MISSING (or dropped steps accumulated so far)
  //----------------------------------------------------------------------
  for (uint64_t s = 0; s < steps; s++) {
    uint64_t t;
    w.tag++;
    t = w.tag;
    if (FLAGS_mcm) {
      print(cvm::HIGH, "process_steps:: hart={}: MCM enabled ... checking tag={} \n", hart, t);
      while (mcm_orders_.find(t) != mcm_orders_.end()) { // MCM sent this order
        print(cvm::HIGH, "process_steps:: hart={}: need to skip tag={} as it has an mcm tag associated with it\n", hart, t);
        w.tag++; // skip it so we don't confuse whisper
        t = w.tag;
        if (skips > 0) {
          skips--; // decrement the skip count
        }
      }
    }
    //----------------------------------------------------------------------------------------------------------------------------------------
    // create pseudo-time-stamp by advancing the timestamp ever Nth whisper step/tag
    // ex: 20 steps = 3 timestamps of T,T+1,T+2  with retire counts of 8,8,4  respectively if CPU can retire max of 8 instructions per clock
    //     We dont' know the real timestamps as that was lost
    //----------------------------------------------------------------------------------------------------------------------------------------
    if ((s % n_retire) == 0) {
      w.time++;
    }

    if (FLAGS_whisper_exec) {
      auto stime = std::chrono::high_resolution_clock::now();
      step(hart, w);
      auto etime = std::chrono::high_resolution_clock::now();
      whisper_time_ = whisper_time_ + (duration_cast<std::chrono::microseconds>(etime - stime).count());
    }

    // Increment step count
    step_++;
  }

  //-------------------------------------------------------
  // Add skips caused by out-of-order tag bits
  //-------------------------------------------------------
  w.tag += skips;

  //------------------------------------------------------
  // now set time to current sim time
  //------------------------------------------------------
  w.time = cycle;

  //------------------------------------------------------
  // Process FINAL steps of the RVFI packet if needed
  //------------------------------------------------------
  for (uint64_t s = 0; s < final_steps; s++) {
    w.tag++;
    //----------------------------------------------------------------------------------------------------------------------------------------
    // create pseudo-time-stamp by advancing the timestamp ever Nth whisper step/tag
    // ex: 20 steps = 3 timestamps of T,T+1,T+2  with retire counts of 8,8,4  respectively if CPU can retire max of 8 instructions per clock
    //     We dont' know the real timestamps as that was lost
    //----------------------------------------------------------------------------------------------------------------------------------------
    if ((s % n_retire) == 0) {
      w.time++;
    }

    if (FLAGS_whisper_exec) {
      auto stime = std::chrono::high_resolution_clock::now();
      step(hart, w);
      auto etime = std::chrono::high_resolution_clock::now();
      //print(cvm::HIGH, "process_steps:: hart={}, cycle={}, FINAL STEP: w.tag={}  w.time={}{\n", hart,cycle,w.tag,w.time);
      whisper_time_ = whisper_time_ + (duration_cast<std::chrono::microseconds>(etime - stime).count());
    }

    // Increment step count
    step_++;
  }

  ppw_ = pw_;
  pw_ = w;
  pd_ = rv_instr_t{};
  psc_stepping_ = false;
}

void bridge::process_dut_excp(hart_id_t hart, uint64_t cause, uint64_t order, uint64_t vec_cmode_first_tag) {
  print(cvm::HIGH, "hart={}: excp_valid=1, excp_cause={:#x}, excp_order={:#x}\n", hart, cause, order);
  prev_dut_trap_cause_ = cause;
  prev_dut_trap_order_ = order;
  prev_vec_cmode_first_tag_ = vec_cmode_first_tag;
  if (cause == LD_ACCESS_FAULT)
    skip_mcm_read_data_check_for_fault(order, 0, 0);
}

void bridge::skip_mcm_read_data_check_for_fault(uint64_t tag, uint64_t addr, unsigned size) {
  if (!FLAGS_mcm)
    return;

  auto it = mcm_read_by_tag_.find(tag);
  if (it != mcm_read_by_tag_.end()) {
    addr = it->second.first;
    size = it->second.second;
  }
  if (addr == 0 || size == 0)
    return;

  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmSkipReadDataCheckRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), addr, size, true)) && FLAGS_whisper_client_check) {
    error("Hart {}: Failed whisper API McmSkipReadDataCheck addr={:#x} size={}\n", id_, addr, size);
  }
}

// DUT interface callback: Instruction Retire
void bridge::process_dut_instr_retire(hart_id_t hart, rv_instr_t& d) {

  print(cvm::HIGH, "process_dut_instr_retire:: hart={}, d.cycle={}, d.pc={:#x}, d.tag={}, d.excp={}, d.ecause={}, d.opcode={:#x}, d.disasm={}\n", hart, d.cycle, d.pc.pc_rdata, d.tag, d.excp, d.ecause, d.opcode, d.disasm);
  print(cvm::HIGH, "                        :: mip_={}, deferred_intr_={} patch_mode_={} trap={}\n", mip_.to_ullong(), deferred_intr_, patch_mode_, d.trap);
  for (const auto& gpr : d.gpr) {
    print(cvm::HIGH, "                        :: grd_addr={}, grd_wdata={:#x}\n", gpr.rd_addr, gpr.rd_wdata);
  }

  if ((d.cycle >= FLAGS_bridge_debug_cycle) & (FLAGS_bridge_debug_cycle > 0) & !debug_on_) {
    print(cvm::MEDIUM, "Setting debug_on_ = true\n");
    debug_on_ = true;
  }
  if ((d.cycle >= FLAGS_bridge_cvm_debug_cycle) & (FLAGS_bridge_cvm_debug_cycle > 0) & !cvm_debug_) {
    print(cvm::MEDIUM, "Setting CVM verbosity to DEBUG\n");
    cvm::logger::set_verbosity(cvm::DEBUG);
    cvm_debug_ = true;
  }

  is_priv_debug_mode_ = ((d.priv == PRIV_DEBUG_ROM) || (d.priv == PRIV_DEBUG_PROGBUF));

  if (FLAGS_mcm & (FLAGS_cosim_period > 0))
    mcm_orders_.erase(d.tag);

  twoStage_ = false;
  iss_insn_recorded_ = false;

  whisper_state_t w{
      .tag = d.tag,
      .time = d.cycle};

  //------------------------------------------------------------------------------------------------------------
  // advance the instruction steps missed when using state-compare method and not sending rvfi packets
  //   - we only advance the missing steps on the FIRST rvfi packet sent on this time-stamp (cycle)
  //------------------------------------------------------------------------------------------------------------
  rvfi_calls_++;

  if (!FLAGS_whisper_exec)
    return;
  w.tag = d.tag;
  w.time = d.cycle;

  // Handle pre-step condition - Debug entry (exception 33)
  // Sets debug_mode_ via enter_debug_mode and pokes DPC/DCSR when +debugrom.
  // Must run before the early return so debug_mode_ is set for both legacy and new flows.
  pre_step_debug_entry(hart, d);

  if ((d.intr && !d.icause && !d.virt_mode) || // icause is set to zero for debug mode
      (d.excp && (d.ecause == CUSTOM_SINGLE_STEP)) ||
      (FLAGS_debugrom && d.excp && (d.ecause == CUSTOM_DBG_ENTRY))) {
    return;
  }

  uint32_t cluster_id = 0;
  uint64_t debug_entry_pc = generate_dm_device_addr(cluster_id) + FLAGS_debug_entry_pc_offset;

  check_debug_mode_entry_via_ebreak(d);

  if (patch_mode_ == EXIT_PATCH && (check_debug_entry_at_patch_exit_ || is_priv_debug_mode_)) {
    bridge_log(cvm::HIGH, "<{}> Patch exit into debug (excp33={}, priv_debug={}), stepping whisper and skipping DE until debug vector\n",
               d.cycle, check_debug_entry_at_patch_exit_, is_priv_debug_mode_);
    check_debug_entry_at_patch_exit_ = false;
    check_intr_at_patch_exit_ = false;
    check_nmi_at_patch_exit_ = false;
    skip_de_until_debug_vector_ = true;
    patch_mode_ = NO_PATCH;

    if (!debug_mode_) {
      pre_step_exception_poke(hart, d);
      pre_step_nmi_check(hart, d, w);
      pre_step_interrupt_process(hart, d);
      w_.clear();
      step(hart, w);
      step_++;
    } else {
      bridge_log(cvm::MEDIUM, "<{}> Already in debug mode, poking whisper PC to debug vector {:#x}\n", d.cycle, debug_entry_pc);
      bool valid = false;
      if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), d.hart, d.cycle, 'p', 0, debug_entry_pc, false, false, valid) || !valid) && FLAGS_whisper_client_check)
        error("Hart {}: Failed to poke whisper PC to debug vector\n", id_);
    }
    debug_mode_ = true;
    return;
  }

  if (skip_de_until_debug_vector_) {
    update_dut_state(hart, d);
    if (d.pc.pc_rdata == debug_entry_pc) {
      bridge_log(cvm::MEDIUM, "<{}> DUT reached debug vector {:#x}, resuming comparison\n", d.cycle, debug_entry_pc);
      skip_de_until_debug_vector_ = false;
    } else {
      return;
    }
  }

  // Handle pre-step condition - Debug exit (+debugrom)
  // Detect DUT exited debug mode (priv!=6) before Whisper steps so Whisper exits first.
  pre_step_debug_exit(hart, d);

  // Handle pre-step condition - Debug
  // Legacy flow (+debugrom=false): poke DUT opcode into Whisper memory before each step
  //   so Whisper executes what the DUT retired (hardcoded ROM doesn't match real execution).
  // New flow (+debugrom=true): real debug ROM ELF loaded into Whisper; skip poke so
  //   Whisper steps natively through the ROM and comparisons are meaningful.
  if (debug_mode_) {
    if (FLAGS_emulate_debug_mode && !FLAGS_debugrom) {
      pre_step_debug_poke(hart, d);
    } else if (!FLAGS_emulate_debug_mode) {
      return;
    }
  }

  // Handle pre-step condition - Exceptions
  pre_step_exception_poke(hart, d);

  // Handle pre-step condition - Interrupts
  pre_step_nmi_check(hart, d, w);
  pre_step_interrupt_process(hart, d);
  lrsc_fail_ = false;

  // Handle pre-step condition - LR/SC fail
  pre_step_lrsc_poke(hart, d);
  imsic_claim_order_pre_step(hart, d);

  // Step whisper
  w_.clear();

  if (patch_mode_ == NO_PATCH || ((patch_mode_ == EXIT_PATCH))) {
    if (patch_mode_ == EXIT_PATCH)
      pre_step_patch_exit_trap_select(hart, d);
    auto stime = std::chrono::high_resolution_clock::now();
    step(hart, w);
    step_++;
    auto etime = std::chrono::high_resolution_clock::now();
    whisper_time_ = whisper_time_ + (duration_cast<std::chrono::microseconds>(etime - stime).count());
  }
  // Update cac with whisper state
  if (!psc_stepping_) {
    if (patch_mode_ == NO_PATCH || patch_mode_ == EXIT_PATCH) {
      bool dut_mem_pa_valid = d.mem_write.valid || d.mem_read.valid;
      uint64_t dut_mem_pa = d.mem_write.valid ? d.mem_write.pa : d.mem_read.pa;
      update_whisper_state(hart, w, d.comp, d.mem_read.page4kX, d.opcode_modified, dut_mem_pa, dut_mem_pa_valid);
    }

    // Update cac with dut state
    update_dut_state(hart, d);
  }

  arch_state(w);

  // Fail right away if unexpected instruction as per plusarg
  // Don't fail on instruction page faults
  std::string instr = cosim_util::get_nth_word(w.disasm, 1);
  if (parser::find(cosim_error_instr_, instr)) {
    if (instr == "illegal" && d.excp && d.ecause == INSN_PAGE_FAULT) {
      // Skip the error
    } else {
      error("Hart {}: Unexpected instruction: +cosim_error_instr {}\n", hart, instr);
      return;
    }
  }

  // Handle post-step conditions - Debug exit
  // Legacy flow: detect debug exit by PC match against FLAGS_debug_exit_pc.
  // New flow (+debugrom): detect dret opcode (0x7b200073) to exit debug mode.
  if (!FLAGS_debugrom && d.pc.pc_rdata == generate_dm_device_addr(cluster_id) + FLAGS_debug_exit_pc_offset) {
    if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperExitDebugRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart))
      error("Hart {}: Failed to exit debug mode\n", id_);
  }
  post_step_debug_poke(hart, d);
  post_step_nmi_check(hart, d, w);
  post_step_interrupt_check(hart, d, w);
  post_step_exception_check(hart, d, w);
  post_step_satp_write_poke(hart, d, w);

  if (excp_in_debug_mode) {
    cac_.ResetStatus(hart);
    return;
  }

  // Save whisper state
  if (patch_mode_ == NO_PATCH || patch_mode_ == EXIT_PATCH) {
    ppw_ = pw_;
    pw_ = w;
    pd_ = d;
    imsic_claim_order_post_step(d, w);
    // Check dut vs whisper
    compare_dut_whisper_state(hart, w, d);
    // Save whisper state
    // Interrupt state
    prev_nmi_ = nmi_;
    prev_hw_mip_ = hw_mip_;
    prev_e_mip_ = e_mip_;
    hw_mip_age_++;
    e_mip_age_++;
    msi_.clear();
    imsic_file_msi_.clear();
  }

  // TLB checks
  if (patch_mode_ == NO_PATCH)
    translation_check(hart, d, w);

  if (patch_mode_ == ENTER_PATCH)
    patch_mode_ = IN_PATCH;

  if (patch_mode_ == EXIT_PATCH) {
    defer_interrupt(hart, d.cycle, 0);
    defer_nmi(hart, d.cycle, 0);
    patch_mode_ = NO_PATCH;
  }
}

void bridge::resynch_whisper_on_patch(hart_id_t hart, rv_instr_t& d, const std::string&, const whisper_state_t& w) {
  if (w.is_load) {
    uint64_t pa = 0;
    if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperGetLastLdStAddressRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, pa))
      error("Hart {}: Failed to get last Load Store Address\n", hart);
    if (resynch_on_pa(pa, d.cycle)) {
      bool valid;
      uint64_t rd = (w.opcode & 0xf80) >> 7;
      resource_id_t rid = resource_id_t{
          .resource = resource_t::int_reg,
          .offset = rd};
      std::vector<bool> bool_vec;
      if (!cac_.GetResource(hart, src_t::dut, rid, bool_vec))
        error("Hart {}: CAC: Failed to GetResource: Register\n", hart);
      uint64_t dword_vec = cac::CreateSizedVec<uint64_t>(bool_vec)[0];
      if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, d.cycle, 'r', rd, dword_vec, false, false, valid) || !valid) && FLAGS_whisper_client_check)
        error("Hart {}: Failed to poke Whisper\n", hart);
    }
  }
}

void bridge::compare_dut_whisper_state(hart_id_t hart, const whisper_state_t& w, rv_instr_t& d) {

  const auto cac_status_verbosity = cvm::HIGH;
  cac_.Step(hart, cvm::logger::check_verbosity(cac_status_verbosity));
  bridge_log(cvm::MEDIUM, "{}", cac_.GetStatusStr(hart));

  std::string resource, dut, iss;
  cac_.GetResourceStr(hart, resource, dut, iss);
  std::string instr = cosim_util::get_nth_word(w.disasm, 1);
  if (instr.substr(0, 3) == "csr") {
    instr = "csr:" + cosim_util::get_nth_word(w.disasm, 3);
  }

  // error on mismatch
  if (!cac_.GetStatus(hart)) {
    cac_.ResetStatus(hart);
    // Resynch whisper with dut state if needed
    // to continue without failing
    if (FLAGS_cosim_resynch) {
      bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[+cosim_resynch]\n", d.cycle);
      resynch(hart, d);
      // One of many other reasons checked
    } else if (resynch_needed(hart, d, instr, w, resource, dut, iss)) {
      resynch(hart, d);
    } else if (patch_mode_ == EXIT_PATCH) {
      bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[exit_patch] mismatch {} - {} DUT: {} ISS: {}\n", d.cycle, resource, instr, dut, iss);
      resynch_whisper_on_patch(hart, d, instr, w);
    } else {
      print_instr_stdout(hart, w);
      print(cvm::NONE, "{}", cac_.GetStatusStr(hart));
      mismatch_res_ = resource;
      mismatch_dut_ = dut;
      mismatch_iss_ = iss;
      if (dut == "")
        dut = "none";
      if (iss == "")
        iss = "none";
      error("Hart {}: Core Arch Checker Mismatch - {} - {} DUT: {} ISS: {}\n", hart, resource, instr, dut, iss);
      return;
    }
  } else {
    //------------------------------------------------------------------------------------------------------------
    // State compares:
    //  - for periodic mode, registers are only updated periodically and so disable GP/FP/VEC comparisons
    //    therefore we could miscompare still from a a device memory read
    //------------------------------------------------------------------------------------------------------------
    if (FLAGS_cosim_period != 0) {
      bool atomic_op = false;
      if (instr.substr(0, 3) == "amo") {
        atomic_op = true;
      }
      if (instr.substr(0, 3) == "csr") {
        instr = "csr:" + cosim_util::get_nth_word(w.disasm, 3);
      }
      if (resynch_needed(hart, d, instr, w, resource, dut, iss) & !atomic_op) {

        if (!(unsupported_csr_access(instr))) {
          for (auto& csr : d.csr) {
            csr.valid = 0;
          }
        }
        resynch(hart, d);
        cac_.ResetStatus(hart);
      }
    }
  }
}

void bridge::process_dut_csr_hw_update(hart_id_t hart, csr_t& c) {
  uint64_t mask = c.csr_wmask & static_cast<uint64_t>(get_csr_poke_mask(hart, c.csr_addr));
  update_csr(hart, src_t::dut, c.csr_addr, c.csr_wdata, mask);
  if (c.csr_addr == vstart.address) {
    dut_vstart_ = (dut_vstart_ & ~c.csr_wmask) | (c.csr_wdata & c.csr_wmask);
    dut_vstart_tag_ = prev_vec_cmode_first_tag_;
  }
}

void bridge::process_dut_instr_group_retire(hart_id_t hart, rv_instr_group_t& d) {
  if (patch_mode_)
    return;
  if (!FLAGS_csr_wr_check)
    return;

  const auto cac_status_verbosity = cvm::HIGH;
  // Step csr cac
  csr_cac_.Step(hart, cvm::logger::check_verbosity(cac_status_verbosity));
  std::string status = csr_cac_.GetStatusStr(hart);
  if (status != "")
    bridge_log(cac_status_verbosity, "CSR {}", status);

  // A CSR resynch excuses only the group compared right after it.
  const bool resynch_csr = resynch_csr_;
  resynch_csr_ = false;

  // error on mismatch
  if (!csr_cac_.GetStatus(hart)) {
    std::string csr, dut, iss;
    csr_cac_.GetResourceStr(hart, csr, dut, iss);
    csr = get_csr_name(csr.substr(2));
    csr_cac_.ResetStatus(hart);
    if (resynch_csr) {
      bridge_log(cvm::MEDIUM, "<{}> CSR HW Resynch: Reason=[csr_sw_resynch?]\n", d.cycle);
    } else {
      for (const auto& token_csr : cosim_resynch_csr_defaults) {
        if (csr.find(token_csr) != std::string::npos) {
          bridge_log(cvm::FULL, "<{}> CSR HW Check Skip: Reason=[found in resynch_csr_defaults list]\n", d.cycle);
          return;
        }
      }
      for (auto& i : d.instrs)
        print_instr_stdout(hart, i);
      print(cvm::NONE, "{}", csr_cac_.GetStatusStr(hart));
      if (FLAGS_whisper_client_check) {
        mismatch_res_ = csr, mismatch_dut_ = dut, mismatch_iss_ = iss;
        if (dut == "")
          dut = "none";
        if (iss == "")
          iss = "none";
        error("Hart {}: CSR Write Mismatch - {} DUT: {} ISS: {}\n", hart, csr, dut, iss);
      }
    }
  }
}

void bridge::update_dut_state(hart_id_t hart, rv_instr_t& d) {
  if (FLAGS_pc_check && (patch_mode_ == NO_PATCH || patch_mode_ == ENTER_PATCH) && !skip_de_until_debug_vector_) {
    update_pc(hart, src_t::dut, d.pc.pc_rdata);
  }
  if (FLAGS_priv_check && (patch_mode_ == NO_PATCH || patch_mode_ == ENTER_PATCH) && !skip_de_until_debug_vector_) {
    if (d.priv == DP)
      d.priv = DE;
    update_priv(hart, src_t::dut, d.priv);
  }
  if (FLAGS_insn_check && !d.comp && !d.ucode && !d.opcode_modified && !is_vector(d.disasm) && !is_cracked_csr(d.disasm) && !(d.disasm.substr(0, 7) == "illegal") && (patch_mode_ == NO_PATCH || patch_mode_ == ENTER_PATCH) && !skip_de_until_debug_vector_) {
    uint32_t opcode = d.opcode;
    // Apply opcode remapping if configured and enabled
    bool skip_update_insn = false;
    if (cosim_remap_opcode_enabled_) {
      auto remap_it = cosim_remap_opcode_.find(d.opcode);
      if (remap_it != cosim_remap_opcode_.end()) {
        opcode = remap_it->second;
        // Skip calling update_insn when opcode remapping is applied
        skip_update_insn = true;
      }
    }
    // RVDE-27405 disable insn_check for:
    // 1: custom vlzero excp 39 occurence - RTL issues a NOP
    // 2: whole register loads and stores during VL=0 for immediate next vlzero exception instruction, RTL again send a NOP
    bool vec_reg_whole_reg = false;
    vec_reg_whole_reg = ((d.opcode & 0x1f00000) == 0x8) && ((d.opcode & 0xc000000) == 0) && (((d.opcode & 0x3f) == 0x7) || ((d.opcode & 0x3f) == 0x27));
    if (custom_vlzero_excp_ && is_vector(d.disasm) && !vec_reg_whole_reg) { // check vec reg which is not whole reg
      skip_update_insn = true;
    } else {
      skip_update_insn = false;
    }
    custom_vlzero_excp_ = false;
    // Only skip the vector-to-nop override; a genuine nop is recorded on both sides.
    if (d.excp && d.ecause == CUSTOM_VLZERO_EXCP && d.uop == opcode_nop) {
      skip_update_insn = !iss_insn_recorded_;
      custom_vlzero_excp_ = true;
    }
    if (!skip_update_insn) {
      update_insn(hart, src_t::dut, opcode);
      // Check for vector non-whole length ld/st instruction when VL=0 entered excp 39
      if (!custom_vlzero_excp_ && !vec_reg_whole_reg && is_vector(d.disasm)) {
        bool valid = false;
        uint64_t data, mask, poke_mask, read_mask;
        uint64_t vl_val = 0;
        if ((cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekCsrRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, vl.address, data, mask, poke_mask, read_mask, valid)) && FLAGS_whisper_client_check)
          vl_val = data & mask;
        if (vl_val == 0)
          print(cvm::MEDIUM, "Warning: DUT didn't enter excp 39 when VL=0 for vector non-whole length ld/st instruction\n"); // Temporarily set to warning until RVDE-27405 is fixed
      }
    }
  }
  if (FLAGS_flags_check && (d.flags != 0)) {
    update_flags(hart, src_t::dut, d.flags);
  }
  if (!d.gpr.empty() || !d.fpr.empty() || !d.vr.empty() || !d.csr.empty()) {
    update_regs(hart, d);
  }
  if (FLAGS_memattr_check && d.mem_read.valid && (!is_vector(d.disasm)) && !lrsc_fail_ && patch_mode_ == NO_PATCH) {
    if (d.mem_read.page4kX) {
      // 4KB page crossing: store both attributes with different offsets
      update_mem_attr(hart, src_t::dut, d.mem_read.attr, 0);         // First page
      update_mem_attr(hart, src_t::dut, d.mem_read.page4kX_attr, 1); // Second page
    } else {
      update_mem_attr(hart, src_t::dut, d.mem_read.attr, 0);
    }
  }
  if (FLAGS_memattr_check && d.mem_write.valid && (!is_vector(d.disasm)) && !lrsc_fail_ && patch_mode_ == NO_PATCH) {
    if (d.mem_write.page4kX) {
      // 4KB page crossing: store both attributes with different offsets
      update_mem_attr(hart, src_t::dut, d.mem_write.attr, 0);         // First page
      update_mem_attr(hart, src_t::dut, d.mem_write.page4kX_attr, 1); // Second page
    } else {
      update_mem_attr(hart, src_t::dut, d.mem_write.attr, 0);
    }
  }
}

// +debugrom: detect debug exit by DUT privilege mode transition before Whisper steps.
// Debug ROM retires have priv==PRIV_DEBUG_ROM/PRIV_DEBUG_PROGBUF; first retire after
// dret has normal priv. Runs pre-step so Whisper exits debug mode before stepping.
void bridge::pre_step_debug_exit(hart_id_t hart, const rv_instr_t& d) {
  if (FLAGS_debugrom && debug_mode_ && d.priv != PRIV_DEBUG_ROM && d.priv != PRIV_DEBUG_PROGBUF) {
    if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperExitDebugRPC>(
            cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart))
      error("Hart {}: Failed to exit debug mode\n", id_);
    rv_debug_t debug{.enter = false, .exit = true, .cycle = d.cycle, .hart = d.hart};
    exit_debug_mode(debug);
  }
}

void bridge::post_step_debug_poke(hart_id_t hart, const rv_instr_t& instr) {
  if (instr.comp && !w_.comp) { // few cases RTL auto expands a compressed OP to 4-byte
    auto client = cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0);
    uint64_t pc;
    bool valid;
    if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekPcRPC>(client, hart, pc) && FLAGS_whisper_client_check) {
      error("Hart {}: Failed to peek PC in debug mode\n", hart);
      return;
    }
    if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(client, hart, instr.cycle, 'p', 0 /*addr*/, pc - 2, false, false, valid) || !valid) && FLAGS_whisper_client_check) {
      error("Hart {}: Failed to poke PC in debug mode\n", hart);
      return;
    }
  }
}

void bridge::check_debug_mode_entry_via_ebreak(const rv_instr_t& instr) {
  dtvec_ebreak_ = false;
  for (auto& csr : instr.csr) {
    if (instr.valid && instr.ucode && csr.valid && (csr.csr_addr == c_dtvec_csr_addr) && (csr.csr_wdata & 0x10) == 0) {
      dtvec_ebreak_ = true;
      if (!debug_mode_) {
        debug_mode_ = !instr.excp && !(instr.priv == PRIV_DEBUG_ROM);
      }
      break;
    }
  }
}

// Pre-step debug entry: handle CUSTOM_DBG_ENTRY (exception 33) before Whisper steps.
// Sets debug_mode_ via enter_debug_mode() and pokes DPC/DCSR when +debugrom.
void bridge::pre_step_debug_entry(hart_id_t hart, const rv_instr_t& d) {
  if (!FLAGS_debugrom || !(d.excp && d.ecause == CUSTOM_DBG_ENTRY))
    return;
  rv_debug_t debug{.enter = true, .exit = false, .cycle = d.cycle, .hart = d.hart};
  enter_debug_mode(debug);
  // TODO: Remove DPC/DCSR poke when Whisper models icount post-trigger correctly.
  for (const auto& csr : d.csr)
    if (csr.valid && (csr.csr_addr == dpc.address || csr.csr_addr == dcsr.address))
      poke_resource(hart, d.cycle, 'c', csr.csr_addr, csr.csr_wdata);
}

void bridge::pre_step_debug_poke(hart_id_t hart, const rv_instr_t& instr) {
  print(cvm::MEDIUM, "Debug pre step poking instruction in Debug mode\n", hart);
  uint32_t cluster_id = 0;
  uint32_t opcode;
  if (instr.pc.pc_rdata == generate_dm_device_addr(cluster_id) + FLAGS_debug_exit_pc_offset) {
    opcode = opcode_nop;
  } else if ((instr.excp && (instr.ecause == 3)) || dtvec_ebreak_) { // This is to exit the abstract cmd routine to Park loop at the end of abstract command completion
    opcode = opcode_ebreak;                                          //E-break opcode
  } else if (instr.excp) {                                           // In case of other exceptions since RVFI only get's u-op codes, can't poke whisper valid opcode to hit exception. Thus we poke illegal opcode to mimic an exception.
    opcode = 0x0;                                                    //Illegal opcode
  } else {
    opcode = instr.opcode;
  }

  poke_mem(hart, 0, instr.pc.pc_rdata, 4 /*Size*/, opcode, false, false);
  return;
}

void bridge::issue_whisper_mcm_read(hart_id_t hart, const mem_t& m, bool cache) {
  bool valid = false;
  if (m.v_ext || (m.amo && m.size > 8)) {
    std::vector<uint64_t> data_vec = create_dword_vec(m.data_vec);
    if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmVecReadRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, m.cycle, m.tag, m.pa, m.size, data_vec, m.elem_idx, m.field, cache, valid) || !valid) && FLAGS_whisper_client_check) {
      error("Hart {}: Failed mcm vec load\n", hart);
    }
  } else {
    if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmReadRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, m.cycle, m.tag, m.pa, m.size, m.data, m.elem_idx, m.field, cache, valid) || !valid) && FLAGS_whisper_client_check) {
      error("Hart {}: Failed mcm load\n", hart);
    }
  }
  bridge_log(cvm::HIGH, "<{}> mcm_read [valid={}, tag={}, addr={:#x}, size={}, data={:#x}]\n",
             m.cycle, valid, m.tag, m.pa, m.size, m.data);
}

void bridge::pre_step_vec_cmode_bus_error_poke(hart_id_t hart, const rv_instr_t& d) {
  if (!d.mem_read.error)
    return;

  const auto vl_write = std::find_if(d.csr.begin(), d.csr.end(), [](const csr_t& c) { return c.valid && c.csr_addr == vl.address; });
  if (vl_write == d.csr.end() || vl_write->csr_wdata == 0)
    return;

  const unsigned fault_elem_ix = vl_write->csr_wdata;
  bool valid;
  bridge_log(cvm::MEDIUM, "<{}> Inject vec cmode fault-only-first bus error with code={} elem_ix={}\n", d.cycle, static_cast<uint64_t>(LD_ACCESS_FAULT), fault_elem_ix);
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperInjectExceptionRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0),
                                                                                          hart, true, LD_ACCESS_FAULT, fault_elem_ix, 0, valid) ||
       !valid) &&
      FLAGS_whisper_client_check) {
    error("Hart {}: Failed whisper API InjectException\n", hart);
  }
}

void bridge::pre_step_exception_poke(hart_id_t hart, const rv_instr_t& d) {
  if (d.excp && (d.ecause == CUSTOM_VEC_CMODE || d.ecause == CUSTOM_MC2_VEC_CMODE)) {
    pre_step_vec_cmode_bus_error_poke(hart, d);
    return;
  }
  const bool load_bus_error = d.mem_read.error && d.mem_read.valid && !d.mem_write.valid;
  const bool pending_load_fault = (d.tag == prev_dut_trap_order_ && prev_dut_trap_cause_ == LD_ACCESS_FAULT);
  if (!d.excp && !load_bus_error && !d.pc.error && !pending_load_fault)
    return;

  uint64_t ecause = d.ecause;
  if ((load_bus_error || pending_load_fault) && ecause != LD_ACCESS_FAULT)
    ecause = LD_ACCESS_FAULT;

  // The reference model has no source for HARDWARE_ERROR, and an uncorrectable error
  // on an implicit access (page table walk) is not reported through pc/mem error flags.

  bool should_inject = parser::find(cosim_resynch_excp_addr_, ecause, d.trap_addr) ||
                       parser::find(cosim_resynch_excp_, ecause) ||
                       d.pc.error ||
                       d.mem_read.error ||
                       pending_load_fault ||
                       (d.excp && ecause == HARDWARE_ERROR);

  if (!should_inject)
    return;

  if (load_bus_error || pending_load_fault)
    skip_mcm_read_data_check_for_fault(d.tag, d.mem_read.pa, d.mem_read.size);

  uint64_t xtval_addr = 0;
  for (auto& c : d.csr) {
    if (c.csr_addr == mtval.address || c.csr_addr == stval.address || c.csr_addr == vstval.address) {
      xtval_addr = c.csr_wdata;
      break;
    }
  }
  if (xtval_addr == 0) {
    if (d.trap_addr != 0)
      xtval_addr = d.trap_addr;
    else if (d.mem_read.valid)
      xtval_addr = d.mem_read.va;
  }

  bool valid;
  bool is_load = d.mem_read.valid || (d.trap_opcode != 0) || load_bus_error || pending_load_fault;
  const bool vec_cmode_elem = is_load && d.tag == prev_vec_cmode_first_tag_ && d.tag == dut_vstart_tag_;
  const unsigned elem_ix = vec_cmode_elem ? static_cast<unsigned>(dut_vstart_) : 0;
  bridge_log(cvm::MEDIUM, "<{}> Inject Exception with code={} is_load={} addr={:#x} elem_ix={}\n", d.cycle, ecause, is_load, xtval_addr, elem_ix);
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperInjectExceptionRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0),
                                                                                          hart, is_load, ecause, elem_ix, xtval_addr, valid) ||
       !valid) &&
      FLAGS_whisper_client_check) {
    error("Hart {}: Failed whisper API InjectException\n", hart);
  }

  if (d.pc.error && ecause == INSN_ACCESS_FAULT)
    num_exceptions_insn_err_access_fault_++;
  if ((d.mem_read.error || pending_load_fault) && ecause == LD_ACCESS_FAULT)
    num_exceptions_ld_err_access_fault_++;
  if (d.mem_read.error && d.ecause == ST_AMO_ACCESS_FAULT)
    num_exceptions_late_st_err_access_fault_++;
  if (d.pc.error && d.ecause == HARDWARE_ERROR)
    num_exceptions_insn_hwerr_fault_++;
  if (d.mem_read.error && d.mem_read.valid && !d.mem_write.valid && d.ecause == HARDWARE_ERROR)
    num_exceptions_ld_hwerr_fault_++;
  if (d.mem_write.error && d.mem_write.valid && d.ecause == HARDWARE_ERROR)
    num_exceptions_late_st_hwerr_fault_++;
}

void bridge::pre_step_lrsc_poke(hart_id_t hart, const rv_instr_t& d) {
  // https://en.wikipedia.org/wiki/Load-link/store-conditional
  if ((d.disasm.find("sc.w") != std::string::npos) ||
      (d.disasm.find("sc.d") != std::string::npos)) {
    // Check if Store-Conditional (SC) failed
    uint64_t fail_code = 1;
    if (d.mem_read.data == fail_code) {
      lrsc_fail_ = true;
      bool valid;
      // Cancel Load-Reserved (LR)
      if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperCancelLrRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, valid) || !valid) && FLAGS_whisper_client_check) {
        error("Hart {}: Failed to CancelLr\n", hart);
      }
    }
  }
}

void bridge::pre_step_nmi_check(hart_id_t hart, const rv_instr_t& d, whisper_state_t& w) {

  if (!d.nmi && nmip_.to_ullong() && !debug_mode_ && patch_mode_ != IN_PATCH && (get_csr(hart, src_t::dut, mnstatus.address) & 8ULL)) {
    for (auto& [key, value] : nmi_age_) {
      bridge_log(cvm::HIGH, "<{}> nmi_age_[{}][{}]++={}\n", w.time, hart, key, value);
      value++;
      if ((value > FLAGS_max_pend_intr_age) && !FLAGS_cosim_resynch && !FLAGS_intr_timeout_resynch) {
        error("Hart {}: Whisper wants to take NMI, DUT does not. cause:[{}] timeout: [{}] retires\n",
              hart, key, FLAGS_max_pend_intr_age);
      }
    }
    return;
  }

  if (!debug_mode_ && patch_mode_ != IN_PATCH && d.nmi) {
    bridge_log(cvm::MEDIUM, "<{}> NMI taken by DUT. dcause:[{}]\n", w.time, d.ncause);
    // Undeferring all NMIs
    defer_nmi(hart, d.cycle, 0);
  }

  // Bad stimulus cases, NMI must not be cleared until cleared from Handler.
  if (d.nmi && !nmip_[d.ncause] && (prev_nmi_.valid != nmi_.valid)) {
    error("Hart {}: NMI cleared without taken\n", hart);
    return;
  }

  // xRET check, interrupt pending must be taken post xRET
  // Hence undeferring all interrupts in post-step of xRET
  // Thus next step takes interrupt in Whisper
  if (cosim_util::is_xret_opcode(w.opcode)) {
    defer_nmi(hart, d.cycle, 0);
    nmi_undeferred_due_to_xret_intr_csr_ = true;
    return;
  }
}

void bridge::pre_step_interrupt_process(hart_id_t hart, const rv_instr_t& d) {
  ++retire_count_;
  if (!imsic_file_bypass_.empty() || !imsic_msi_ahead_.empty())
    expire_imsic_file_bypass(hart, d.cycle);
  // Set mip ages for resynch cases
  if (prev_hw_mip_ != hw_mip_)
    hw_mip_age_ = 0;
  if (prev_e_mip_ != e_mip_ || msi_.size() != 0)
    e_mip_age_ = 0;
  for (auto& [key, value] : whisper_mip_age_)
    value++;
  for (auto& [key, value] : whisper_mip_clr_age_)
    value++;
  for (auto& [key, value] : dut_mip_age_)
    value++;
  for (auto& [key, value] : dut_mip_clr_age_)
    value++;

  latest_imsic_.second++; // age increase

  pre_step_trap_pending_restore(hart, d);

  bool w_intr = false, w_virt_mode = false;
  uint64_t w_cause = 0;
  check_interrupt(hart, d.cycle, w_intr, w_cause, w_virt_mode);

  // Age a deferred interrupt only once the DUT mip shows its cause pending;
  // retires spent in the pin-to-mip pipeline lie outside the retire-queue
  // bound that max_pend_intr_age expresses.
  if (w_intr && w_cause < 64 && dut_mip_.test(w_cause))
    deferred_intr_age_[w_cause]++;

  // If DUT takes interrupt, then undefer all interrupts
  // Exception: If Interrupts asserted during ucode sequence then do not undefer those interrupts as they are not yet visible to RTL.
  // Interrupts raised in Whisper after the last DUT retire were not visible when the DUT selected
  // this interrupt, so they stay deferred for this step in the same way as the ucode window.
  if (d.intr) {
    uint64_t dut_intr_bit = intr_mip_bit(d.icause, d.virt_mode);
    const bool dut_intr_bit_raised_after_last_retire = !d.virt_mode && (intr_during_ucode_ | mip_changed_since_last_step_).test(dut_intr_bit);
    intr_during_ucode_.reset(dut_intr_bit);
    release_imsic_bypass_hold_on_take(d.cycle, dut_intr_bit);
    std::bitset<64> keep_deferred = intr_during_ucode_ | mip_changed_since_last_step_;
    keep_deferred.reset(dut_intr_bit);
    mip_changed_since_last_step_.reset();
    if (dut_intr_bit_raised_after_last_retire && patch_mode_ == NO_PATCH)
      pre_step_trap_pending_withhold(hart, d, dut_intr_bit);
    if (w_intr && (w_cause != dut_intr_bit) && keep_deferred.test(w_cause))
      bridge_log(cvm::MEDIUM, "<{}> Whisper cause {} raised after last retire, deferred for DUT cause {}\n", d.cycle, intr_name(w_cause), intr_name(dut_intr_bit));
    defer_interrupt(hart, d.cycle, 0 | keep_deferred.to_ullong());
    if (keep_deferred.to_ullong() != 0)
      intr_partially_deferred_ = true;
    for (auto it = deferred_intr_age_.begin(); it != deferred_intr_age_.end();) {
      if (!keep_deferred.test(it->first))
        deferred_intr_age_.erase(it++);
      else
        it++;
    }
    return;
  }

  // xRET check, interrupt pending must be taken post xRET
  // Hence undeferring all interrupts in post-step of xRET
  // Thus next step takes interrupt in Whisper
  // w_ keeps the xRET across unstepped patch-routine retires; only the retire after the step undefers
  if (patch_mode_ == NO_PATCH && cosim_util::is_xret_opcode(w_.opcode)) {
    // If xRET is seen, then undefer all interrupts except for those that asserted during xRET or
    // After xRET and before next instruction retires.
    defer_interrupt(hart, d.cycle, 0 | ((tmp_mip_latest_ ^ last_step_mip_) | mip_changed_since_last_step_).to_ullong());
    intr_undeferred_due_to_xret_intr_csr_ = true;
  }
  // TODO: Add interrupt CSRs check for undeferring interrupts
  // else if (cosim_util::is_csr_opcode(w_.opcode, csr_addr) && interrupt_csrs_for_check_.find(csr_addr) != interrupt_csrs_for_check_.end()){
  //   // If CSR opcode is seen, then undefer all interrupts
  //   defer_interrupt(hart, d.cycle, 0);
  //   intr_undeferred_due_to_xret_intr_csr_ = true;
  // }

  if (intr_undeferred_due_to_xret_intr_csr_) {
    uint64_t w_defer_mip = 0;
    peek_deferred_interrupts(hart, w_defer_mip);
    if (w_defer_mip != 0) {
      for (auto it = deferred_intr_age_.begin(); it != deferred_intr_age_.end();) {
        if (!(w_defer_mip & (1ULL << it->first)))
          it = deferred_intr_age_.erase(it);
        else
          ++it;
      }
    } else
      deferred_intr_age_.clear();
  }

  // Update last_step_mip_ for next step
  last_step_mip_ = tmp_mip_latest_;
  mip_changed_since_last_step_.reset();
}

// A cause the DUT mip shows pending now, or showed until a few retires ago. The
// retire-queue bound covers the distance between a commit and its trap record.
bool bridge::dut_pending_recently(uint64_t intr_bit) {
  if (intr_bit >= 64)
    return false;
  if (dut_mip_.test(intr_bit))
    return true;
  auto age = dut_mip_clr_age_.find(intr_bit);
  return age != dut_mip_clr_age_.end() && age->second <= FLAGS_max_pend_intr_age;
}

void bridge::pre_step_trap_pending_restore(hart_id_t hart, const rv_instr_t& d) {
  uint64_t intr_bit = 0;
  if (patch_mode_ == ENTER_PATCH) {
    trap_restore_at_patch_exit_ = d.intr && d.icause != 0 && dut_pending_recently(intr_mip_bit(d.icause, d.virt_mode));
    return;
  }
  if (patch_mode_ == EXIT_PATCH) {
    if (!check_intr_at_patch_exit_ || !trap_restore_at_patch_exit_)
      return;
    trap_restore_at_patch_exit_ = false;
    intr_bit = intr_mip_bit(check_intr_at_patch_cause_, check_intr_at_patch_virt_);
  } else if (patch_mode_ == NO_PATCH && d.intr && d.icause != 0) {
    intr_bit = intr_mip_bit(d.icause, d.virt_mode);
    if (!dut_pending_recently(intr_bit))
      return;
  } else {
    return;
  }
  if (intr_bit >= 64)
    return;

  bool w_intr = false, w_virt_mode = false;
  uint64_t w_cause = 0;
  check_interrupt(hart, d.cycle, w_intr, w_cause, w_virt_mode);
  if (w_intr && w_cause == intr_bit)
    return;
  peek_mip(hart, d.cycle, tmp_mip_latest_);
  if (tmp_mip_latest_.test(intr_bit))
    return;

  bridge_log(cvm::MEDIUM, "<{}> DUT trap on {} after Whisper lost the pending bit, re-raising it for this step\n", d.cycle, intr_name(intr_bit));
  tmp_mip_latest_.set(intr_bit);
  poke_mip(hart, d.cycle, tmp_mip_latest_);
  trap_restored_mip_.set(intr_bit);
}

// The Whisper deferral mask is indexed by mip bit and gates mip and sip alike. With
// mideleg[n]=0 and mvien[n]=1, sip[n] aliases mvip[n] while mip[n] is a separate
// machine-level source, so undeferring bit n for a supervisor-level trap on n also
// exposes mip[n]. A mip[n] raised after the last DUT retire was not visible when the
// DUT selected its trap and is withheld from Whisper for this step.
void bridge::pre_step_trap_pending_withhold(hart_id_t hart, const rv_instr_t& d, uint64_t intr_bit) {
  const bool dut_trap_to_supervisor = std::any_of(d.csr.begin(), d.csr.end(), [](const csr_t& c) { return c.valid && c.csr_addr == scause.address; });
  if (!dut_trap_to_supervisor)
    return;

  uint64_t w_mideleg = 0;
  peek_resource(hart, 'c', mideleg.address, w_mideleg);
  if ((w_mideleg >> intr_bit) & 1)
    return;

  std::bitset<64> w_mip;
  peek_mip(hart, d.cycle, w_mip);
  if (!w_mip.test(intr_bit))
    return;

  bridge_log(cvm::MEDIUM, "<{}> DUT trap on {} at supervisor level, machine-level mip bit raised after last retire withheld for this step\n", d.cycle, intr_name(intr_bit));
  w_mip.reset(intr_bit);
  poke_mip(hart, d.cycle, w_mip);
  trap_withheld_mip_.set(intr_bit);
}

// Mask interrupts/NMIs raised during the patch so the exit step takes the DUT's entry trap
void bridge::pre_step_patch_exit_trap_select(hart_id_t hart, const rv_instr_t& d) {
  if (!check_nmi_at_patch_exit_ && !check_intr_at_patch_exit_)
    return;

  std::bitset<64> w_mip;
  uint64_t w_defer_mip = 0;
  peek_mip(hart, d.cycle, w_mip);
  peek_deferred_interrupts(hart, w_defer_mip);
  bool w_seip = false;
  peek_seip(hart, d.cycle, w_seip);
  uint64_t defer_mip = w_mip.to_ullong() | w_defer_mip | (uint64_t{w_seip} << SEI);
  uint64_t defer_nmip = nmip_.to_ullong();

  if (check_nmi_at_patch_exit_) {
    defer_nmip &= ~(uint64_t{1} << check_nmi_at_patch_cause_);
  } else {
    uint64_t intr_bit = intr_mip_bit(check_intr_at_patch_cause_, check_intr_at_patch_virt_);
    defer_mip &= ~(uint64_t{1} << intr_bit);
    release_imsic_bypass_hold_on_take(d.cycle, intr_bit);
  }

  bridge_log(cvm::MEDIUM, "<{}> Patch exit: Whisper step must take the DUT entry trap (nmi={} ncause={} intr={} icause={} virt={}) defer_mip={:#x} defer_nmi={:#x}\n",
             d.cycle, check_nmi_at_patch_exit_, check_nmi_at_patch_cause_, check_intr_at_patch_exit_, check_intr_at_patch_cause_, check_intr_at_patch_virt_, defer_mip, defer_nmip);
  defer_interrupt(hart, d.cycle, defer_mip);
  defer_nmi(hart, d.cycle, defer_nmip);
}

void bridge::post_step_interrupt_check(hart_id_t hart, const rv_instr_t& d, const whisper_state_t& w) {

  // Return the bit withheld for this trap step before any early return below.
  const std::bitset<64> trap_withheld_mip = trap_withheld_mip_;
  if (trap_withheld_mip.any()) {
    std::bitset<64> w_mip;
    peek_mip(hart, d.cycle, w_mip);
    poke_mip(hart, d.cycle, w_mip | trap_withheld_mip);
    trap_withheld_mip_.reset();
  }

  // Drop the bit re-raised for this trap step before any early return below.
  if (trap_restored_mip_.any()) {
    peek_mip(hart, d.cycle, tmp_mip_latest_);
    tmp_mip_latest_ &= ~trap_restored_mip_;
    poke_mip(hart, d.cycle, tmp_mip_latest_);
    trap_restored_mip_.reset();
  }

  // Check deferred interrupt at patch exit (mirrors NMI exit check)
  if (patch_mode_ == EXIT_PATCH && check_intr_at_patch_exit_) {
    if (!w_.intr)
      error("Hart {}: DUT took interrupt at patch entry, Whisper did not at patch exit. dcause:[{}] virt:[{}]\n",
            hart, check_intr_at_patch_cause_, check_intr_at_patch_virt_);
    else if (check_intr_at_patch_cause_ != w_.icause || check_intr_at_patch_virt_ != w_.virt_mode)
      error("Hart {}: Interrupt cause mismatch at patch exit, whisper:{} virt:{} dut:{} virt:{}\n",
            hart, w_.icause, w_.virt_mode, check_intr_at_patch_cause_, check_intr_at_patch_virt_);
    check_intr_at_patch_exit_ = false;
    return;
  }

  if (d.intr && !w_.intr && !FLAGS_cosim_resynch) {
    // If Debug mode intterupt is seen, don't flag an error, Whisper gets poked based on PC fetches
    if (d.icause == 0)
      return;

    // If entering patch mode, defer the interrupt check to patch exit
    // (mirrors NMI handling at patch entry)
    if (patch_mode_ == ENTER_PATCH) {
      check_intr_at_patch_exit_ = true;
      check_intr_at_patch_cause_ = d.icause;
      check_intr_at_patch_virt_ = d.virt_mode;
      bridge_log(cvm::MEDIUM, "<{}> Interrupt detected at patch entry, deferring to exit. dcause:[{}]\n", w.time, d.icause);
      return;
    }

    error("Hart {}: DUT took interrupt, Whisper did not. dcause:[{}]\n", hart, d.icause);
    return;
  }

  if (intr_undeferred_due_to_xret_intr_csr_) {
    if (!d.intr && w_.intr) {
      error("Hart {}: Whisper took Interrupt, DUT did not after xRET or intr CSR write. wcause: [{}]", hart, w_.icause);
    }
    intr_undeferred_due_to_xret_intr_csr_ = false;
    return;
  }

  // DUT cause should match whisper cause
  if ((d.intr && w_.intr) && (d.icause != w_.icause) && !FLAGS_cosim_resynch) {
    print_instr_stdout(hart, w);
    error("Hart {}: DUT vs Whisper interrupt cause mismatch. dcause:[{}] wcause:[{}]\n", hart, d.icause, w_.icause);
    return;
  }

  if (d.intr) {
    num_taken_interrupts_[static_cast<intr>(d.icause)]++;
  }

  // New check for Whisper wants to take interrupt, DUT does not.
  // Traverse deferred interrupt ages, if greater than max pending age then check if whisper wants to take that interrupt or not.
  for (const auto& [cause, age] : deferred_intr_age_) {
    if (age > FLAGS_max_pend_intr_age) {
      print_instr_stdout(hart, w);
      error("Hart {}: Whisper wants to take interrupt, DUT did not after [{}] retires. wcause: [{}]\n",
            hart, FLAGS_max_pend_intr_age, cause);
      return;
    }
  }

  // A cause raised during the trap ucode is selectable by the DUT only once the
  // ucode has retired, and an op picked ahead of that selection retires first.
  // While Whisper would take such a cause and the DUT mip shows it pending, it
  // stays deferred with its age: the next DUT interrupt undefers it and
  // max_pend_intr_age bounds the wait, as for a cause raised after this retire.
  bool hold_ucode_intr = false;
  if (intr_partially_deferred_ && intr_during_ucode_.any()) {
    bool w_intr = false, w_virt_mode = false;
    uint64_t w_cause = 0;
    check_interrupt(hart, d.cycle, w_intr, w_cause, w_virt_mode);
    hold_ucode_intr = w_intr && w_cause < 64 && intr_during_ucode_.test(w_cause) && dut_mip_.test(w_cause);
    if (hold_ucode_intr)
      bridge_log(cvm::MEDIUM, "<{}> Whisper cause {} raised during trap ucode, kept deferred until the DUT takes an interrupt\n", d.cycle, intr_name(w_cause));
  }

  // Reset intr_during_ucode_ as Whisper step has been completed
  intr_during_ucode_.reset();
  if (intr_partially_deferred_) {
    intr_partially_deferred_ = false;
    if (!hold_ucode_intr) {
      deferred_intr_age_.clear();
      defer_interrupt(hart, d.cycle, 0);
    }
  }

  // The returned bit is still ahead of the DUT, so it is deferred again: the next DUT
  // interrupt or xRET undefers it and max_pend_intr_age bounds the wait.
  if (trap_withheld_mip.any()) {
    uint64_t w_defer_mip = 0;
    peek_deferred_interrupts(hart, w_defer_mip);
    defer_interrupt(hart, d.cycle, w_defer_mip | trap_withheld_mip.to_ullong());
  }

  if (poke_time_csr_post_step_) {
    poke_time_csr(hart, d.cycle, timer_state_.timeCsr);
    poke_time_csr_post_step_ = false;
  }

  // Post step, update previous mip
  tmp_mip_prev_ = tmp_mip_latest_;
}

void bridge::post_step_nmi_check(hart_id_t hart, const rv_instr_t& d, whisper_state_t& w) {

  if (patch_mode_ == EXIT_PATCH && check_nmi_at_patch_exit_) {
    if (!w_.nmi)
      error("Hart {}: DUT took NMI at patch entry, Whisper did not at patch exit. dcause:[{}]\n", hart, check_nmi_at_patch_cause_);
    else if (check_nmi_at_patch_cause_ != w_.ncause)
      error("Hart {}: NMI cause mismatch, whisper:{} dut: {}\n", hart, w_.ncause, check_nmi_at_patch_cause_);
    check_nmi_at_patch_exit_ = false;
    return;
  }

  if (d.nmi && !w_.nmi && patch_mode_ == ENTER_PATCH) {
    check_nmi_at_patch_exit_ = true;
    check_nmi_at_patch_cause_ = d.ncause;
    bridge_log(cvm::MEDIUM, "<{}> NMI detected. dut: whisper:[{}, {}]\n", w.time, check_nmi_at_patch_exit_, check_nmi_at_patch_cause_);
    return;
  }

  if (!d.nmi && !w_.nmi)
    return;

  bridge_log(cvm::MEDIUM, "<{}> NMI detected. dut:[{}, {}] whisper:[{}, {}]\n", w.time, d.nmi, d.ncause, w_.nmi, w_.ncause);

  if (d.nmi && !w_.nmi && !FLAGS_cosim_resynch) {
    print_instr_stdout(hart, w);
    error("Hart {}: DUT took NMI, Whisper did not. Cause: {}\n", hart,
          nmi_to_string.count(static_cast<nmi>(d.ncause)) ? nmi_to_string.at(static_cast<nmi>(d.ncause)) : std::to_string(d.ncause));
    return;
  }

  if (!d.nmi && w_.nmi && !FLAGS_cosim_resynch && !debug_mode_ && patch_mode_ != IN_PATCH) {
    print_instr_stdout(hart, w);
    error("Hart {}: Whisper took NMI, DUT did not. Cause: {}\n", hart,
          nmi_to_string.count(static_cast<nmi>(w_.ncause)) ? nmi_to_string.at(static_cast<nmi>(w_.ncause)) : std::to_string(w_.ncause));
    return;
  }

  if (d.nmi && w_.nmi && (d.ncause != w_.ncause) && !FLAGS_cosim_resynch) {
    print_instr_stdout(hart, w);
    error("Hart {}: DUT vs Whisper NMI cause mismatch. Dut: {}, Whisper: {}\n", hart,
          nmi_to_string.count(static_cast<nmi>(d.ncause)) ? nmi_to_string.at(static_cast<nmi>(d.ncause)) : std::to_string(d.ncause),
          nmi_to_string.count(static_cast<nmi>(w_.ncause)) ? nmi_to_string.at(static_cast<nmi>(w_.ncause)) : std::to_string(w_.ncause));
    return;
  }

  if (nmi_undeferred_due_to_xret_intr_csr_) {
    if (!d.nmi && w_.nmi) {
      error("Hart {}: Whisper took NMI, DUT did not after xRET or NMI CSR write. wcause: [{}]", hart, w_.ncause);
    }
    nmi_undeferred_due_to_xret_intr_csr_ = false;
    return;
  }
}

void bridge::post_step_exception_check(hart_id_t hart, const rv_instr_t& d, whisper_state_t& w) {

  if (patch_mode_ != NO_PATCH) {
    if (d.excp && d.ecause == CUSTOM_DBG_ENTRY && !check_debug_entry_at_patch_exit_) {
      bridge_log(cvm::MEDIUM, "<{}> Debug entry (exception 33) during patch mode, deferring\n", d.cycle);
      check_debug_entry_at_patch_exit_ = true;
      deferred_debug_entry_.cycle = d.cycle;
      deferred_debug_entry_.enter = true;
      deferred_debug_entry_.exit = false;
      deferred_debug_entry_.hart = d.hart;
    }
    return;
  }

  if (debug_mode_ && FLAGS_emulate_debug_mode && (d.excp)) {
    excp_in_debug_mode = true;
    return;
  } else {
    excp_in_debug_mode = false;
  }

  if (!d.excp && !w_.excp) {
    return;
  }

  if (d.excp && parser::find(cosim_error_excp_, d.ecause)) {
    error("Hart {}: Unexpected exception: +cosim_error_excp {} ({})\n", hart, d.ecause,
          excp_name(d.ecause));
    return;
  }

  if (d.excp && is_custom_excp(d.ecause)) {
    bridge_log(cvm::MEDIUM, "<{}> Custom exception detected: {}  {:#x}\n", d.cycle, d.ecause, d.pc.pc_rdata);

    // Vector conservative mode (both causes mark cmode entry)
    if (d.ecause == CUSTOM_VEC_CMODE || d.ecause == CUSTOM_MC2_VEC_CMODE) {
      resynch(hart, d);
    } else if (d.ecause == CUSTOM_DBG_ENTRY) { // custom debug mode enter exception
      rv_debug_t debug;
      debug.cycle = d.cycle;
      debug.enter = true;
      debug.exit = false;
      debug.hart = d.hart;
      enter_debug_mode(debug);
      if (FLAGS_emulate_debug_mode)
        excp_in_debug_mode = true;
    }
    return;
  }

  bridge_log(cvm::MEDIUM, "<{}> Exception detected. dut:[{}, {}] whisper:[{}, {}]\n", w.time, d.excp, d.ecause, w_.excp, w_.ecause);

  if (d.excp && !w_.excp && !FLAGS_cosim_resynch) {
    print_instr_stdout(hart, w);
    error("Hart {}: DUT took exception, Whisper did not. Cause: {}\n", hart,
          excp_name(d.ecause));
    return;
  }

  if (w_.excp && !d.excp && !FLAGS_cosim_resynch) {
    print_instr_stdout(hart, w);
    error("Hart {}: Whisper took exception, DUT did not. Cause: {}\n", hart,
          excp_name(w_.ecause));
    return;
  }

  if (d.excp && w_.excp && (d.ecause != w_.ecause) && !FLAGS_cosim_resynch) {
    print_instr_stdout(hart, w);
    error("Hart {}: DUT vs Whisper exception cause mismatch. Dut: {}, Whisper: {}\n", hart,
          excp_name(d.ecause),
          excp_name(w_.ecause));
    return;
  }

  num_exceptions_[static_cast<excp>(d.ecause)]++;
  if (w_.ecause == 3 && w_.disasm.find("ebreak") == std::string::npos)
    num_trig_breakpoint_++;

  // If DUT indicates retire on ucode trap handler, extra step not needed
  if (FLAGS_retire_ucode_trap) {
    return;
  }

  step(hart, w);
  bridge_log(cvm::MEDIUM, "<{}> Whisper Step #{}: Extra step due to exception\n", w.time, step_);
  bool dut_mem_pa_valid = d.mem_write.valid || d.mem_read.valid;
  uint64_t dut_mem_pa = d.mem_write.valid ? d.mem_write.pa : d.mem_read.pa;
  update_whisper_state(hart, w, d.comp, d.mem_read.page4kX, d.opcode_modified, dut_mem_pa, dut_mem_pa_valid);
}

bool bridge::is_custom_excp(uint64_t cause) {
  return (cause >= 25 && cause <= 55);
}

void bridge::post_step_satp_write_poke(hart_id_t hart, const rv_instr_t& d, const whisper_state_t& w) {
  if (!FLAGS_delay_satp_update)
    return;

  // Save satp updates and apply only when sfence.vma is seen
  if (w.disasm.find("satp") != std::string::npos) {
    for (auto& c : w_.csr) {
      if (c.csr_addr == satp.address) {
        new_satp_ = c.csr_wdata;

        uint16_t new_mode_asid = (new_satp_ >> 44) & 0xffff;
        uint16_t mode_asid = (satp_ >> 44) & 0xffff;
        if (new_mode_asid != mode_asid) {
          satp_ = new_satp_;
          return;
        }
        bridge_log(cvm::MEDIUM, "<{}> Whisper Step #{}: SATP write, don't apply till sfence.vma\n", w.time, step_);
        bool valid = false;
        if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, d.cycle, 'c', satp.address, satp_, false, false, valid)) && FLAGS_whisper_client_check) {
          error("Hart {}: Failed to poke SATP\n", hart);
          return;
        }
      }
    }
  }

  if (w.disasm.find("sfence.vma") != std::string::npos) {
    if (satp_ == new_satp_)
      return;

    satp_ = new_satp_;
    bridge_log(cvm::MEDIUM, "<{}> Whisper Step #{}: sfence.vma, apply SATP write\n", w.time, step_);
    bool valid = false;
    if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, w.time, 'c', satp.address, new_satp_, false, false, valid)) && FLAGS_whisper_client_check) {
      error("Hart {}: Failed to poke new SATP\n", hart);
      return;
    }
  }
}

void bridge::update_whisper_state(hart_id_t hart, whisper_state_t& w, bool dut_is_compressed, bool page4kX, bool dut_opcode_modified, uint64_t dut_mem_pa, bool dut_mem_pa_valid) {

  w_.valid = true;
  w_.cycle = w.time;
  w_.tag = w.tag;
  w_.priv = w.priv_mode;
  w_.opcode = w.opcode;
  w_.trap = w.trap;
  w_.comp = is_compressed(w.disasm);
  w_.ucode = is_ucode(w.disasm) || w.trap; // system opcode
  w_.mem_read.valid = w.is_load;
  w_.pc.valid = true;
  w_.pc.pc_rdata = w.pc;

  zicbom_ = false;
  if (((w.opcode & 0x7fff) == 0x200f) && (((w.opcode >> 20) & 0xfff) <= 2)) { // cbo - inval, clean , flush
    zicbom_ = true;
    if (!FLAGS_mcm && (w.opcode >> 20 == 0)) { // cbo.inval and no mcm RVDE-18801
      if (dut_mem_pa_valid)
        cvm::registry::messenger.signal<cbo_inval_nomcm_s>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.SYSMOD", 0), cbo_inval_nomcm_s(dut_mem_pa));
      else
        error("cbo.inval with mem_write.valid == 0, RVFI physical address not available\n");
    }
  }

  if (FLAGS_pc_check)
    update_pc(hart, src_t::iss, w.pc);

  if (FLAGS_priv_check)
    update_priv(hart, src_t::iss, w.priv_mode);

  // FIXME Instruction byte checking disabled for vectors till we find a way to
  // differentiate cracked instructions
  iss_insn_recorded_ = FLAGS_insn_check && !(w_.comp || dut_is_compressed) && !w_.ucode && !is_vector(w.disasm) && !is_cracked_amocas(w.disasm) && !is_cracked_csr(w.disasm) && !(w.disasm.substr(0, 7) == "illegal") && !dut_opcode_modified && (patch_mode_ == NO_PATCH);
  if (iss_insn_recorded_)
    update_insn(hart, src_t::iss, w.opcode);

  if (FLAGS_flags_check && (w.fp_flags != 0))
    update_flags(hart, src_t::iss, w.fp_flags);

  for (auto i = 0u; i < w.change_count; i++) {
    if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperChangeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, w.resource, w.address, w.value,
                                                                                  w.valid)) {
      error("Hart {}: Failed to get whisper changes\n", hart);
      return;
    }
    print_resource(hart, w);
    // Populate w_ with bridge_if struct
    if (w.resource == 'r') {
      w_.gpr.emplace_back(true, w.address, w.value);
      update_regs(hart, w);
    }
    if (w.resource == 'f') {
      w_.fpr.emplace_back(true, w.address, w.value);
      update_regs(hart, w);
    }
    if (w.resource == 'v') {
      // w_.vr.valid = true;
      // w_.vr.vrd_addr = w.address;
      // w_.vr.vrd_wdata = w.value;
      update_regs(hart, w, i);
    }
    if (w.resource == 'c') {
      csr_t c;
      c.valid = true;
      c.csr_addr = w.address & 0xfff;
      c.csr_wdata = w.value;
      w_.csr.push_back(c);
      update_regs(hart, w);
      if (c.csr_addr == vtype.address)
        vtype_ = w.value;
    }
    if (w.resource == 'm') {
      w_.mem_write.valid = true;
      w_.mem_write.va = w.address;
      w_.mem_write.data = w.value;
      if ((w.address < device_address_map_sp_base_addr() + device_address_map_sp_size()) && (w.address >= device_address_map_sp_base_addr()))
        num_sp_accesses_++;
    }
  }

  // Whisper only performs the AMOCAS store when the compare matches
  if (!w_.trap && !w.is_cancelled && is_cracked_amocas(w.disasm)) {
    for (const auto& width : amocas_widths_) {
      if (w.disasm.find("amocas." + width) != std::string::npos) {
        if (w_.mem_write.valid)
          num_amocas_pass_[width]++;
        else
          num_amocas_fail_[width]++;
      }
    }
  }

  if (is_vector(w.disasm) && !is_vset(w.disasm)) {
    if (w_.trap) {
      num_vector_++;
      num_vector_excp_++;
    } else if (!w.is_cancelled) {
      num_vector_++;
      num_vector_by_vtype_[vtype_str(vtype_)]++;
    }
  }

  // Mem attributes
  // Disabling mem_attr checks for vectors currently
  if (FLAGS_memattr_check && !(w_.trap || w.is_cancelled) && !is_vector(w.disasm) && !is_cracked_amocas(w.disasm) && (w_.mem_read.valid || w_.mem_write.valid || zicbom_) && patch_mode_ == NO_PATCH) {
    bool valid;
    uint64_t first_pma;
    uint64_t second_pma;
    // Use extended whisperPeek to get both value (first PMA) and address (second PMA if misaligned)
    auto client = cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0);
    if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekExtendedRPC>(client, hart, 's', WhisperSpecialResource::EffMemAttr, first_pma, second_pma, valid) || !valid) && FLAGS_whisper_client_check) {
      error("Hart {}: Failed whisper API call - whisperEffMemAttr\n", hart);
      return;
    }

    // First PMA is always in value field
    update_mem_attr(hart, src_t::iss, first_pma, 0);

    if (page4kX) {
      update_mem_attr(hart, src_t::iss, second_pma, 1);
    }
  }

  // Interrupts/Exceptions
  if (w_.trap) {
    bool cause_valid = false;
    bool cause_virt = false;
    uint64_t cause = 0;
    uint64_t ncause = 0;
    for (auto& c : w_.csr) {
      if (c.csr_addr == mncause.address) {
        cause_valid = true;
        ncause = c.csr_wdata;
      }
      if ((c.csr_addr == mcause.address) || (c.csr_addr == scause.address) || (((w.priv_mode == VU) || (w.priv_mode == VS)) && (c.csr_addr == vscause.address))) {
        cause_valid = true;
        cause = c.csr_wdata;
        cause_virt = (c.csr_addr == vscause.address);
      }
    }
    if (!cause_valid)
      return;

    w_.virt_mode = false;
    if ((ncause >> 63) & 0x1) {
      w_.nmi = true;
      w_.ncause = (ncause & 0x3);
    } else if ((cause >> 63) & 0x1) {
      w_.intr = true;
      w_.icause = (cause & 0x3f);
      w_.virt_mode = cause_virt;
    } else {
      w_.excp = true;
      w_.ecause = (cause & 0xff);
    }
  }
}

// Print functions
void bridge::print_instr_stdout(hart_id_t hart, const rv_instr_t& d) {
  print(cvm::MEDIUM, "<{}> Instr Group Step #{}: [Hart={}, Mode={}, Tag={}, Trap={}, PC={:#x}, Opcode={:#x}, Disasm={}]\n",
        d.cycle, step_, hart, d.priv, d.tag, d.trap, d.pc.pc_rdata, d.opcode, d.disasm);
}

void bridge::print_instr(hart_id_t hart, const whisper_state_t& w) {
  bridge_log(cvm::MEDIUM, "<{}> Whisper Step #{}: [Hart={}, Mode={}, Tag={}, Trap={}, Cancelled={}, ChangeCount={}, PC={:#x}, Opcode={:#x}, Disasm={}]\n",
             w.time, step_, hart, w.priv_mode, w.tag, w.trap, w.is_cancelled, w.change_count, w.pc, w.opcode, w.disasm);
}

void bridge::print_instr_stdout(hart_id_t hart, const whisper_state_t& w) {
  print(cvm::MEDIUM, "<{}> Whisper Step #{}: [Hart={}, Mode={}, Tag={}, Trap={}, ChangeCount={}, PC={:#x}, Opcode={:#x}, Disasm={}]\n",
        w.time, step_, hart, w.priv_mode, w.tag, w.trap, w.change_count, w.pc, w.opcode, w.disasm);
}

void bridge::print_resource(hart_id_t hart, const whisper_state_t& w) {
  bridge_log(cvm::MEDIUM, "<{}> Whisper Step #{}: [Hart={}, Mode={}, Tag={}, Resource={}, Addr={:#x}, Data={:#x}]\n",
             w.time, step_, hart, w.priv_mode, w.tag, (char)w.resource, w.address, w.value);
}

bool bridge::is_indirect_reg(const std::string& instr) {
  if ((instr.find("csrr") != std::string::npos) && (instr.find("ireg") != std::string::npos)) {
    return true;
  }
  return false;
}

void bridge::step(hart_id_t hart, whisper_state_t& w) {
  bool valid;

  try {
    if (((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperStepRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, w.time, w.tag, w.pc, w.opcode, w.change_count, w.disasm, w.priv_mode, w.fp_flags, w.trap, w.stop, w.is_load, w.is_cancelled, valid)) || !valid) && FLAGS_whisper_client_check) {
      error("Hart {}: Failed to step whisper\n", hart);
      return;
    }
  }

  // WdRiscv::CoreException::SnapshotAndStop not caught!
  catch (const WdRiscv::CoreException& ce) {
    if (ce.type() == WdRiscv::CoreException::Snapshot) {
      if (!snapshot_taken && !cvm::registry::messenger.call<whisperClient<uint64_t>::whisperSnapshotSaveRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0))) {
        error("Hart {}: Failed to save whisper shanpshot\n", hart);
      }
      w.stop = 0;
      w.trap = 0;
      w.force_resynch = true;
      snapshot_taken = true;
      print_instr(hart, w);
      // continue simulation
      return;
    }

    throw;
  }

  // Print instruction
  print_instr(hart, w);
}

// Push DUT register state to cac
void bridge::update_regs(hart_id_t hart, const rv_instr_t& d) {
  // GPR -- disable this checking in PSC mode
  if ((FLAGS_gpr_check) & (FLAGS_cosim_period == 0)) {
    // RVFI may report rd_wdata=0 on a load that took access fault; Whisper
    // correctly leaves the dest register unchanged after InjectException.
    const bool load_fault = (d.excp && d.ecause == LD_ACCESS_FAULT && d.mem_read.valid) ||
                            (d.mem_read.error && d.mem_read.valid && !d.mem_write.valid) ||
                            (d.tag == prev_dut_trap_order_ && prev_dut_trap_cause_ == LD_ACCESS_FAULT);
    for (const auto& gpr : d.gpr) {
      if (gpr.valid) {
        if (load_fault)
          continue;
        update_regs(hart, src_t::dut, resource_t::int_reg, gpr.rd_addr, {gpr.rd_wdata});
        if (patch_mode_ != NO_PATCH) {
          uint64_t data;
          get_gp_reg(gpr.rd_addr, data);
          update_regs(hart, src_t::iss, resource_t::int_reg, gpr.rd_addr, {data});
        }
      }
    }
  }
  // FPR -- disable this checking in PSC mode
  if ((FLAGS_fpr_check) & (FLAGS_cosim_period == 0)) {
    for (const auto& fpr : d.fpr) {
      if (fpr.valid) {
        update_regs(hart, src_t::dut, resource_t::fp_reg, fpr.frd_addr, {fpr.frd_wdata});
        if (patch_mode_ != NO_PATCH) {
          uint64_t data;
          get_fp_reg(fpr.frd_addr, data);
          update_regs(hart, src_t::iss, resource_t::fp_reg, fpr.frd_addr, {data});
        }
      }
    }
  }

  // VR -- disable this checking in PSC mode
  if ((FLAGS_vec_check) & (FLAGS_cosim_period == 0)) {
    for (auto& vr : d.vr) {
      if (vr.valid) {
        update_regs(hart, src_t::dut, resource_t::vec_reg, vr.vrd_addr, create_dword_vec(vr.vrd_wdata));
        if (patch_mode_ != NO_PATCH) {
          std::array<std::uint8_t, 32> data;
          std::vector<uint64_t> data64;
          get_vec_reg(vr.vrd_addr, data);
          for (int j = 0; j < 4; j++) {
            uint64_t q = 0;
            for (int k = 0; k < 8; k++)
              q = q | uint64_t(data[8 * j + k]) << (k * 8);
            data64.push_back(q);
          }
          update_regs(hart, src_t::iss, resource_t::vec_reg, vr.vrd_addr, std::move(data64));
        }
      }
    }
  }

  // CSR
  for (auto& c : d.csr) {
    uint64_t data = modify_csr_data(hart, c.csr_addr, c.csr_wdata, d.priv);
    uint64_t mask = modify_csr_mask(hart, c.csr_addr, c.csr_wdata, c.csr_wmask);
    if (FLAGS_csr_rd_check) {
      if ((hypervisor_csr_map_.find(c.csr_addr) != hypervisor_csr_map_.end()) && (!hyp_enabled())) {
      } else {
        update_csr(hart, src_t::dut, c.csr_addr, data, mask);
      }
      if (patch_mode_ != NO_PATCH) {
        bool valid;
        uint64_t w_data, w_mask, w_poke_mask, w_read_mask;
        if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekCsrRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, c.csr_addr, w_data, w_mask, w_poke_mask, w_read_mask, valid)) && FLAGS_whisper_client_check) {
          error("Hart {}: Failed to peek csr : {:#x} in step()\n", hart, c.csr_addr);
        }
        update_csr(hart, src_t::iss, c.csr_addr, data, mask);
      }
      if (c.csr_addr == fflags.address)
        update_csr(hart, src_t::dut, fcsr.address, data, mask);
      else if (c.csr_addr == frm.address) {
        data = data << 5;
        mask = mask << 5;
        update_csr(hart, src_t::dut, fcsr.address, data, mask, false, false);
      } else if (c.csr_addr == fcsr.address) {
        uint64_t mask_fcsr = mask;
        mask = mask_fcsr & 0x1f;
        update_csr(hart, src_t::dut, fflags.address, data, mask, false, false);
        data = data >> 5;
        mask = (mask_fcsr >> 5) & 0x7;
        update_csr(hart, src_t::dut, frm.address, data, mask, false, false);
      } else if (c.csr_addr == misa.address) { // misa.H update changes
        if (c.csr_wmask & 0x80) {
          if (c.csr_wdata & 0x80) {
            if (!misa_h_) {
              // Restore CSR values from the temporary map when misa.H becomes one, rvde-20315
              if (FLAGS_hyp_save_restore_en) {
                for (const auto& [addr, value] : hypervisor_masked_csrs_) {
                  bool valid = false;
                  uint64_t peek_value = 0;
                  uint64_t poke_value = 0;
                  if (is_custom_csr(addr)) { // whisper is not aware that this reg + these bits are Hypervisor dependent, so do it manually
                    poke_custom_hypervisor_fields(hart, d.cycle, addr, hypervisor_mask_map_[addr], value);
                    continue;
                  }
                  if (addr == mip.address || addr == mvip.address) {
                    if (addr == mvip.address)
                      continue;
                    uint64_t mvip_value = get_csr(id_, src_t::dut, mvip.address);
                    mask = 0xffffffffffffffffULL;
                    update_csr(hart, src_t::iss, addr, value, mask, false, false);
                    update_csr(hart, src_t::iss, mvip.address, mvip_value, mask, false, false);
                    std::bitset<64> mip_bits;
                    peek_mip(hart, d.cycle, mip_bits);
                    auto old_mvip = mvip_;
                    poke_value = (peek_value & ~hypervisor_mask_map_[mip.address]) | (value & hypervisor_mask_map_[mip.address]);
                    mvip_ = (mvip_ & ~hypervisor_mask_map_[mvip.address]) | (mvip_ & hypervisor_mask_map_[mvip.address]);
                    poke_mip(hart, d.cycle, mip_bits | std::bitset<64>(poke_value));
                    tmp_mip_latest_ = mip_bits | std::bitset<64>(poke_value);
                    bridge_log(cvm::MEDIUM, "<{}> Restoring hypervisor masked CSR MIP and MVIP, DUT values: {:#x}/{:#x} ISS: old/new MIP: {:#x}/{:#x} old/new MVIP: {:#x}/{:#x} \n", d.cycle, value, mvip_value, mip_bits.to_ullong(), tmp_mip_latest_.to_ullong(), old_mvip, mvip_);

                  } else {
                    mask = 0xffffffffffffffffULL;
                    update_csr(hart, src_t::iss, addr, value, mask, false, false);
                    if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, 'c', addr, peek_value, valid)) && FLAGS_whisper_client_check) {
                      error("Hart {}: Failed to poke CSR addr: {:#x}\n", hart, addr);
                      return;
                    }
                    poke_value = (peek_value & ~hypervisor_mask_map_[addr]) | (value & hypervisor_mask_map_[addr]);
                    if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, d.cycle, 'c', addr, poke_value, false, false, valid)) && FLAGS_whisper_client_check) {
                      error("Hart {}: Failed to poke CSR addr: {:#x}\n", hart, addr);
                      return;
                    }
                    if (addr == medeleg.address) {
                      mask = 0xF00400;
                      update_csr(hart, src_t::dut, medeleg.address, poke_value, mask, false, false);
                    }
                  }
                }
              }
            }
            misa_h_ = 1;
            mask = 0x1444;
            update_csr(hart, src_t::dut, mideleg.address, 0x1444, mask, false, false);
          } else {
            if (misa_h_) {
              // Save CSR values to the temporary map when misa.H becomes zero, rvde-20315
              if (FLAGS_hyp_save_restore_en) {
                for (const auto& [addr, field_mask] : hypervisor_mask_map_) {
                  if (is_custom_csr(addr)) {
                    peek_resource(hart, 'c', addr, hypervisor_masked_csrs_[addr]);
                    poke_custom_hypervisor_fields(hart, d.cycle, addr, field_mask, 0);
                  } else if (addr == mip.address)
                    hypervisor_masked_csrs_[addr] = tmp_mip_latest_.to_ullong();
                  else
                    hypervisor_masked_csrs_[addr] = get_csr(id_, src_t::dut, addr);
                }
              }
            }
            misa_h_ = 0;
            mask = 0xF00400;
            update_csr(hart, src_t::dut, medeleg.address, 0, mask, false, false);
            mask = 0x1444;
            update_csr(hart, src_t::dut, mideleg.address, 0, mask, false, false);
          }
        }
      }
      if ((hypervisor_mask_map_.find(c.csr_addr) != hypervisor_mask_map_.end())) {
        uint64_t saved_mask = modify_csr_mask(hart, c.csr_addr, c.csr_wdata, c.csr_wmask);
        if (!misa_h_ && FLAGS_hyp_save_restore_en && is_custom_csr(c.csr_addr)) {
          saved_mask &= ~hypervisor_mask_map_[c.csr_addr];
          poke_custom_hypervisor_fields(hart, d.cycle, c.csr_addr, hypervisor_mask_map_[c.csr_addr], 0);
        }
        hypervisor_masked_csrs_[c.csr_addr] = (data & saved_mask) | (hypervisor_masked_csrs_[c.csr_addr] & ~saved_mask) | (hypervisor_masked_csrs_[c.csr_addr] & hypervisor_mask_map_[c.csr_addr]);
      }
    }
  }
}

// Push DUT mem attr to cac
// Currently disabling mem_attr checks for vectors
// offset: 0 for first page attribute, 1 for second page attribute (4KB page crossing)
void bridge::update_mem_attr(hart_id_t hart, src_t src, uint32_t data, uint32_t offset) {
  resource_id_t mem_attr = resource_id_t{
      .resource = resource_t::mem_attr,
      .offset = offset};
  // Supported sttributes - [type:11, cacheability:12]
  uint32_t masked_data = data & 0x1800;
  if (!cac_.SetResource(hart, src, mem_attr, std::move(cac::CreateBitVec<uint64_t>(masked_data)))) {
    error("Hart {}: CAC: Failed to SetResource {}\n", hart, mem_attr.ToString());
  }
}

std::bitset<256> create_bitset(uint64_t dword_vec_array[vlen / 64]) {
  std::bitset<256> result;

  // Iterate through the array and concatenate each value to the result bitset
  for (size_t i = 0; i < vlen / 64; ++i) {
    for (size_t j = 0; j < 64; ++j) {
      size_t bit_index = i * 64 + j;
      bool bit_value = (dword_vec_array[i] & (uint64_t(1) << j)) != 0;
      result[bit_index] = bit_value;
    }
  }

  return result;
}

// Push whisper register state to cac
void bridge::update_regs(hart_id_t hart, const whisper_state_t& w, uint32_t vec_slice_index) {
  // Register changes - r, f, v,
  // uint64_t dword_vec_array [vlen/64] = {0};
  uint32_t vec_slices = vlen / 64;

  switch (w.resource) {
  case 'r':
    if ((FLAGS_gpr_check) & (FLAGS_cosim_period == 0))
      update_regs(hart, src_t::iss, resource_t::int_reg, w.address, {w.value});
    break;
  case 'f':
    if ((FLAGS_fpr_check) & (FLAGS_cosim_period == 0))
      update_regs(hart, src_t::iss, resource_t::fp_reg, w.address, {w.value});
    break;
  case 'v':
    if ((FLAGS_vec_check) & (FLAGS_cosim_period == 0)) {
      dword_vec_array[vec_slice_index % vec_slices] = w.value;
      if ((vec_slice_index % vec_slices) == (vec_slices - 1)) {
        update_regs(hart, src_t::iss, resource_t::vec_reg, w.address, std::vector<uint64_t>(dword_vec_array, dword_vec_array + sizeof(dword_vec_array) / sizeof(dword_vec_array[0])));
        vr_t vr;
        vr.valid = true;
        vr.vrd_addr = w.address;
        vr.vrd_wdata = create_bitset(dword_vec_array);
        w_.vr.push_back(vr);
      }
    }
    break;
  case 'c':
    if (FLAGS_csr_rd_check) {
      // Check if PMP entry is locked
      if (w.address >= pmpaddr0.address && w.address <= pmpaddr15.address) {
        bool valid = false;
        uint64_t pmpcfg, mask, reset, read_mask;
        uint64_t i, pmp_cfg_reg, pmp_cfg_index;
        // For PMP addresses, which bits of the pmpcfgs to look for
        i = w.address - pmpaddr0.address;
        pmp_cfg_reg = ((i * 8) / 64) * 2;
        pmp_cfg_index = (i * 8) % 64;
        if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekCsrRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, pmpcfg0.address + pmp_cfg_reg, pmpcfg, mask, reset, read_mask, valid)) && FLAGS_whisper_client_check) {
          error("Hart {}: Failed to peek CSR : PMACFG0\n", hart);
        }
        if ((pmpcfg >> (pmp_cfg_index + 7)) & 0x1)
          break;
      }
      update_csr(hart, src_t::iss, w.address & 0xfff, w.value);
    }
    break;
  default:
    break;
  }
}

// Utility functions
void bridge::update_pc(hart_id_t hart, src_t src, uint64_t data) {
  resource_id_t pc = resource_id_t{
      .resource = resource_t::pc_reg,
      .offset = 0};
  if (!cac_.SetResource(hart, src, pc, std::move(cac::CreateBitVec<uint64_t>(data)))) {
    error("Hart {}: CAC: Failed to SetResource {}\n", hart, pc.ToString());
  }
}

void bridge::update_insn(hart_id_t hart, src_t src, uint32_t data) {
  resource_id_t insn = resource_id_t{
      .resource = resource_t::insn_bytes,
      .offset = 0};
  if (!cac_.SetResource(hart, src, insn, std::move(cac::CreateBitVec<uint64_t>(data)))) {
    error("Hart {}: CAC: Failed to SetResource {}\n", hart, insn.ToString());
  }
}

void bridge::update_flags(hart_id_t hart, src_t src, uint32_t data) {
  resource_id_t flags = resource_id_t{
      .resource = resource_t::flags,
      .offset = 0};
  if (!cac_.SetResource(hart, src, flags, std::move(cac::CreateBitVec<uint64_t>(data)))) {
    error("Hart {}: CAC: Failed to SetResource {}\n", hart, flags.ToString());
  }
}

void bridge::update_priv(hart_id_t hart, src_t src, uint32_t data) {
  resource_id_t priv = resource_id_t{
      .resource = resource_t::priv_mode,
      .offset = 0};
  if (!cac_.SetResource(hart, src, priv, std::move(cac::CreateBitVec<uint64_t>(data)))) {
    error("Hart {}: CAC: Failed to SetResource {}\n", hart, priv.ToString());
  }
}

void bridge::update_regs(hart_id_t hart, src_t src, resource_t resource, uint64_t addr, const std::vector<uint64_t>&& dword_vec) {
  if ((src == src_t::dut) && (resource == resource_t::int_reg) && (addr == 0)) {
    return;
  }
  resource_id_t rid = resource_id_t{
      .resource = resource,
      .offset = addr};
  if (!cac_.SetResource(hart, src, rid, std::move(cac::CreateBitVec<uint64_t>(dword_vec)))) {
    error("Hart {}: CAC: Failed to SetResource {}\n", hart, rid.ToString());
  }
}

bool bridge::disable_pa_check_vec(hart_id_t hart) {
  bool valid = false;
  uint64_t data, mask, poke_mask, read_mask;
  uint64_t vl_val = 0;
  uint64_t vtype_val;
  uint64_t vlmax = 0;

  if ((cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekCsrRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, vtype.address, data, mask, poke_mask, read_mask, valid)) && FLAGS_whisper_client_check) {

    vtype_val = data & mask;               // getting the vtype csr
    int sew_enc = (vtype_val & 0x38) >> 3; // encoded sew
    int sew;

    if (sew_enc == 0)
      sew = 8;
    if (sew_enc == 1)
      sew = 16;
    if (sew_enc == 2)
      sew = 32;
    if (sew_enc == 3)
      sew = 64;

    int vlmul_enc = (vtype_val & 0x7);

    if (vlmul_enc == 0)
      vlmax = 256 / sew;
    if (vlmul_enc == 1)
      vlmax = 512 / sew;
    if (vlmul_enc == 2)
      vlmax = 1024 / sew;
    if (vlmul_enc == 3)
      vlmax = 2048 / sew;
    if (vlmul_enc == 5)
      vlmax = 256 / (8 * sew);
    if (vlmul_enc == 6)
      vlmax = 256 / (4 * sew);
    if (vlmul_enc == 7)
      vlmax = 256 / (2 * sew);
  }

  if ((cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekCsrRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, vl.address, data, mask, poke_mask, read_mask, valid)) && FLAGS_whisper_client_check)
    vl_val = data & mask;

  if (vl_val < vlmax)
    return true;
  return false;
}

void bridge::arch_state(whisper_state_t& w) {

  if (w.resource == 'c') {
    if (w.address == mstatus.address) {
      if (w.value & 0x20000) {
        mprv_ = 1;
        mpp_ = ((w.value) & 0x1800) >> 11;
        mpv_ = ((w.value) & 0x8000000000) >> 39;
      } else {
        mprv_ = 0;
      }
    }
  }
}

bool bridge::is_vector(const std::string& instr) {
  if (instr.substr(0, 1) == "v")
    return true;
  return false;
}

bool bridge::is_compressed(const std::string& instr) {
  if (instr.substr(0, 2) == "c.")
    return true;
  return false;
}

bool bridge::is_ucode(const std::string& instr) {
  if ((instr.find("mret") != std::string::npos) ||
      (instr.find("mnret") != std::string::npos) ||
      (instr.find("sret") != std::string::npos) ||
      (instr.find("dret") != std::string::npos) ||
      (instr.find("ecall") != std::string::npos) ||
      (instr.find("ebreak") != std::string::npos) ||
      (FLAGS_fcvt_cracked && ((instr.find("fcvt.d.l") != std::string::npos) ||
                              (instr.find("fcvt.d.w") != std::string::npos))) ||
      (FLAGS_scalar_fp64_er &&
       ((instr.find("fnmadd.d") != std::string::npos) ||
        (instr.find("fmadd.d") != std::string::npos) ||
        (instr.find("fmsub.d") != std::string::npos) ||
        (instr.find("fnmsub.d") != std::string::npos) ||
        (instr.find("fadd.d") != std::string::npos) ||
        (instr.find("fsub.d") != std::string::npos) ||
        (instr.find("fmul.d") != std::string::npos) ||
        (instr.find("fdiv.d") != std::string::npos) ||
        (instr.find("fsqrt.d") != std::string::npos) ||
        (instr.find("fsgnj.d") != std::string::npos) ||
        (instr.find("fsgnjn.d") != std::string::npos) ||
        (instr.find("fsgnjx.d") != std::string::npos) ||
        (instr.find("fmin.d") != std::string::npos) ||
        (instr.find("fmax.d") != std::string::npos) ||
        (instr.find("fcvt.d.s") != std::string::npos) ||
        (instr.find("fli.d") != std::string::npos) ||
        (instr.find("fminm.d") != std::string::npos) ||
        (instr.find("fmaxm.d") != std::string::npos) ||
        (instr.find("fround.d") != std::string::npos) ||
        (instr.find("froundnx.d") != std::string::npos))))
    return true;
  return false;
}

bool bridge::is_cracked_csr(const std::string& instr) {
  for (int i = 3; i <= 10; ++i) {
    std::string t = "mhpmevent" + std::to_string(i);
    size_t pos = instr.find(t);
    if (pos != std::string::npos &&
        (pos == 0 || !std::isalnum(instr[pos - 1])) &&
        (pos + t.size() == instr.size() || !std::isalnum(instr[pos + t.size()]))) {
      return true;
    }
  }

  size_t csr_pos = instr.find("csr");
  if (csr_pos != std::string::npos) {
    for (size_t i = 0; i + 4 < instr.size(); ++i) {
      if (instr[i] == 'c') {
        int val = 0;
        for (int j = 1; j <= 3; ++j) {
          char ch = instr[i + j];
          if (!isxdigit(ch))
            break;
          val = val * 16 + (isdigit(ch) ? ch - '0' : tolower(ch) - 'a' + 10);
        }
        if (val >= 0x803 && val <= 0x810)
          return true;
      }
    }
  }

  return false;
}

bool bridge::is_cracked_amocas(const std::string& instr) {
  return instr.find("amocas") != std::string::npos;
}

bool bridge::is_vset(const std::string& instr) {
  return instr.substr(0, 4) == "vset";
}

std::string bridge::vtype_str(uint64_t vtype_val) {
  static const std::map<int, std::string> lmul_names = {{0, "1"}, {1, "2"}, {2, "4"}, {3, "8"}, {5, "f8"}, {6, "f4"}, {7, "f2"}};
  if (vtype_val >> 63)
    return "vill";
  int sew = 8 << ((vtype_val & 0x38) >> 3);
  int lmul_enc = vtype_val & 0x7;
  auto lmul = lmul_names.find(lmul_enc);
  return fmt::format("e{}_m{}", sew, lmul != lmul_names.end() ? lmul->second : "rsvd");
}

bool bridge::resynch_needed(const hart_id_t& hart, const rv_instr_t& d, const std::string& instr, const whisper_state_t& w, std::string& resource, std::string& dut, std::string& iss) {
  uint32_t cluster_id = 0;

  if (d.mem_read.valid && resynch_on_pa(d.mem_read.pa, d.cycle)) {
    return true;
  }

  if (resynch_on_instr(hart, instr, d.cycle, resource, dut, iss, d, w) && (instr != "illegal")) {
    return true;
  }

  if (d.intr && d.icause == 0) {
    bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[Debug Mode Interrupt]\n", d.cycle);
    return true;
  }

  if (!FLAGS_debugrom && d.pc.pc_rdata == generate_dm_device_addr(cluster_id) + FLAGS_debug_exit_pc_offset) {
    bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[debug exit]\n", d.cycle);
    return true;
  }

  // Whisper cancelled post-trigger instruction that DUT completed
  if (w.is_cancelled && !d.excp && !d.intr && patch_mode_ != EXIT_PATCH)
    return true;

  if (w.force_resynch)
    return true;

  // TODO: Revisit when Whisper models icount/step trigger interactions correctly.
  if (FLAGS_debugrom) {
    uint32_t csr_addr;
    if (debug_mode_ && cosim_util::is_csr_opcode(d.opcode, csr_addr) && csr_addr >= tselect.address && csr_addr <= tinfo.address)
      return true;
    if (instr == "csr:minstret" || instr == "csr:minstreth")
      return true;
  }

  return false;
}

bool bridge::resynch_on_pa(const uint64_t& pa, const uint64_t& cycle) {

  if (clint_read(pa)) {
    bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[clint_read]\n", cycle);
    return true;
  }
  if (htif_read(pa)) {
    bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[htif_read]\n", cycle);
    return true;
  }
  if (debug_mem_access(pa)) {
    bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[debug mem access]\n", cycle);
    return true;
  }
  if (boot_read(pa)) {
    bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[boot_read]\n", cycle);
    return true;
  }
  if (tbox_read(pa)) {
    bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[tbox_read]\n", cycle);
    return true;
  }
  if (cbo_inv_access(pa)) {
    print(cvm::FULL, "CBO Inval address detected in bridge -> RESYNCH\n");
    return true;
  }
  if (uart_access(pa)) {
    bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[uart_access]\n", cycle);
    return true;
  }
  if (sc_slice_status(pa)) {
    bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[sc slice status]\n", cycle);
    return true;
  }
  if (unsupported_mmr_access(pa)) {
    bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[mmr_access]\n", cycle);
    return true;
  }
  return false;
}

bool bridge::resynch_on_instr(const hart_id_t& hart, const std::string& instr, const uint64_t& cycle, std::string& resource, std::string& dut, std::string& iss, const rv_instr_t& d, const whisper_state_t& w) {

  if (hpm_counter_read(instr)) {
    bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[hpm_counter_read]\n", cycle);
    return true;
  }
  if (intr_csrs_mismatch(hart, instr, resource, dut, iss, cycle, d, w)) {
    return true;
  }
  if (instr.find("seed") != std::string::npos) {
    bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[seed csr]\n", cycle);
    return true;
  }

  if (unsupported_csr_access(instr)) {
    bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[unsupported_csr_access]\n", cycle);
    return true;
  }
  if (FLAGS_cosim_resynch_instr != "") {
    std::stringstream ss(FLAGS_cosim_resynch_instr);
    while (ss.good()) {
      std::string s;
      std::getline(ss, s, ',');
      if ((instr.find(s) != std::string::npos) && (s != "")) {
        bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[+cosim_resynch_instr={} for instr={}]\n", cycle, FLAGS_cosim_resynch_instr, instr);
        return true;
      }
    }
  }
  return false;
}

bool bridge::clint_read(const uint64_t& pa) {
  // Prefix match: cluster memmaps use per-cluster tags (aclint_cl0..15), not
  // a single "clint"/"aclint" entry, so exact-tag lookup never matched (RVBBL-6555).
  return memmap::instance().in_range_prefix("aclint", pa) ||
         memmap::instance().in_range_prefix("clint", pa);
}

bool bridge::tbox_read(const uint64_t& pa) {
  return memmap::instance().in_range({"trickbox"}, pa);
}

bool bridge::boot_read(const uint64_t& pa) {
  return memmap::instance().in_range({"boot"}, pa);
}

bool bridge::intr_csrs_mismatch(const hart_id_t& hart, const std::string& instr, std::string&, std::string& dut, std::string& iss, const uint64_t cycle, const rv_instr_t& d, const whisper_state_t&) {

  uint32_t csr_addr;
  if (!cosim_util::is_csr_opcode(d.opcode, csr_addr))
    return false;
  bridge_log(cvm::MEDIUM, "<{}> Trying to Resynch: Reason=[intr_csrs_mismatch] [csr_addr={:#x}] instr: {}\n", cycle, csr_addr, instr);
  auto is_match = [](uint64_t diff, std::unordered_map<uint32_t, uint32_t>& deferred_age, uint32_t threshold_age) {
    for (uint32_t bit = 0; diff > 0; diff >>= 1, bit++) {
      if (diff & 1) {
        auto it = deferred_age.find(bit);
        if (it == deferred_age.end() || (deferred_age[bit] > threshold_age))
          return false;
      }
    }
    return true;
  };

  if (FLAGS_mip_resynch &&
      std::any_of(interrupt_csrs_to_resynch_.begin(), interrupt_csrs_to_resynch_.end(),
                  [csr_addr](csr_base* csr) { return csr->address == csr_addr; })) {
    if (dut != "" && iss != "") {
      uint64_t dut_val = std::stoull(dut, nullptr, 16);
      uint64_t iss_val = std::stoull(iss, nullptr, 16);
      auto dut_val_diff = dut_val & ~iss_val;
      auto iss_val_diff = iss_val & ~dut_val;
      uint64_t cac_csr_val = get_csr(hart, src_t::dut, csr_addr);
      if (iss_val == cac_csr_val) {
        bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[Recent HW update] [dut={:#x}, iss={:#x}, cac={:#x}]\n", cycle, dut_val, iss_val, cac_csr_val);
        return true;
      }
      if ((csr_addr == vsip.address) ||
          ((d.priv == VS) && (csr_addr == sip.address))) {
        dut_val_diff <<= 1;
        iss_val_diff <<= 1;
      }
      if (csr_addr == mtopi.address || csr_addr == vstopi.address || csr_addr == stopi.address) {
        bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[xtopi_mismatch]\n", cycle);
        uint64_t dut_intr_val = dut_val >> 16;
        uint64_t iss_intr_val = iss_val >> 16;
        bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[xtopi_mismatch] [dut_intr_val={:#x}, iss_intr_val={:#x}]\n", cycle, dut_intr_val, iss_intr_val);
        auto is_match_for_xtopi = [](uint64_t intr_index, std::unordered_map<uint32_t, uint32_t>& deferred_age, uint32_t threshold_age) {
          auto it = deferred_age.find(intr_index);
          if (it == deferred_age.end())
            return true;
          if (deferred_age[intr_index] > threshold_age)
            return false;
          return true;
        };

        if (is_match_for_xtopi(dut_intr_val, whisper_mip_clr_age_, FLAGS_mip_resynch_threshold) &&
            is_match_for_xtopi(iss_intr_val, whisper_mip_age_, FLAGS_mip_resynch_threshold)) {
          bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[Interrupt not visible at time of read] [dut={:#x}, iss={:#x}]\n", cycle, dut_val, iss_val);
          return true;
        }
        if (is_match_for_xtopi(dut_intr_val, dut_mip_clr_age_, FLAGS_mip_resynch_threshold) &&
            is_match_for_xtopi(iss_intr_val, dut_mip_age_, FLAGS_mip_resynch_threshold)) {
          bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[Recent DUT Interrupt] [dut={:#x}, iss={:#x}]\n", cycle, dut_val, iss_val);
          return true;
        }
      }
      bool match = true;
      match &= is_match(dut_val_diff, whisper_mip_clr_age_, FLAGS_mip_resynch_threshold);
      match &= is_match(iss_val_diff, whisper_mip_age_, FLAGS_mip_resynch_threshold);
      if (match) {
        bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[Recently Deferred Interrupt] [dut={:#x}, iss={:#x}]\n", cycle, dut_val, iss_val);
        return true;
      }
      match = true;
      match &= is_match(dut_val_diff, dut_mip_clr_age_, FLAGS_mip_resynch_threshold);
      match &= is_match(iss_val_diff, dut_mip_age_, FLAGS_mip_resynch_threshold);
      if (match) {
        bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[Recent DUT Interrupt] [dut={:#x}, iss={:#x}]\n", cycle, dut_val, iss_val);
        return true;
      }
    }
  }
  if (FLAGS_topei_resynch && imsic_claim_order_resynch(hart, d))
    return true;
  if (imsic_claimed_identity_reported(d))
    return false;
  if (FLAGS_topei_resynch && (csr_addr == mtopei.address || csr_addr == stopei.address || csr_addr == vstopei.address)) {
    if (e_mip_age_ < FLAGS_mip_resynch_threshold || msi_.size() != 0) {
      bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[topei_mismatch]\n", cycle);
      return true;
    }
  }
  if (FLAGS_topei_resynch && (csr_addr == hgeip.address)) {
    if (e_mip_age_ < FLAGS_mip_resynch_threshold || msi_.size() != 0) {
      bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[hgeip_mismatch]\n", cycle);
      return true;
    }
  }
  const bool guest_file_csr = (csr_addr == hgeip.address) || (csr_addr == vstopei.address) || (csr_addr == vstopi.address) ||
                              ((d.priv == VS) && ((csr_addr == stopei.address) || (csr_addr == stopi.address)));
  if (FLAGS_topei_resynch && guest_file_csr && dut != "" && iss != "" &&
      imsic_guest_bypass_resynch(hart, csr_addr, d.priv == VS, std::stoull(dut, nullptr, 16), std::stoull(iss, nullptr, 16), cycle))
    return true;
  return false;
}

bool bridge::debug_mem_access(const uint64_t& pa) {
  uint32_t cluster_id = 0;
  if (debug_mode_ && pa >= generate_dm_device_addr(cluster_id) + FLAGS_debug_mem_base_offset && pa < (generate_dm_device_addr(cluster_id) + FLAGS_debug_mem_base_offset + FLAGS_debug_mem_size))
    return true;
  return false;
}

bool bridge::unsupported_mmr_access(const uint64_t& pa) {
  if (pa >= mmr_lo_addr() && pa < mmr_hi_addr())
    return true;
  if (pa >= sep_base_ && pa < sep_end_)
    return true;

  return false;
}

bool bridge::htif_read(const uint64_t& pa) {
  return memmap::instance().in_range({"htif"}, pa);
}

bool bridge::hpm_counter_read(const std::string& instr) {
  if ((instr.find("hpmcounter") != std::string::npos) ||
      (instr.find("time") != std::string::npos) ||
      (instr.find("stimecmp") != std::string::npos) ||
      (instr.find("vstimecmp") != std::string::npos) ||
      (instr.find("scountovf") != std::string::npos) || //FIXME: poke events to whisper
      (instr.find("cycle") != std::string::npos))
    return true;
  return false;
}

bool bridge::unsupported_csr_access(const std::string& instr) {
  if ((instr.find("fe_dbg_mux_sel") != std::string::npos) ||
      ((instr.find("c_") != std::string::npos) && !(is_csr_allowlist(instr.substr(4))))) {
    return true;
  }
  return false;
}

bool bridge::cbo_inv_access(const uint64_t& pa) {
  if ((pa >> 6) == (curr_cbo_inv_addr_ >> 6))
    return true;
  return false;
}

bool bridge::uart_access(const uint64_t& pa) {
  return memmap::instance().in_range({"uart0"}, pa);
}

bool bridge::sc_slice_status(const uint64_t& pa) {
  if ((pa & 0xffffffffffff0fff) == sc_slice_base_)
    return true;
  return false;
}

// Poke resources in whisper
void bridge::resynch(hart_id_t hart, const rv_instr_t& d) {
  bool valid = false;

  // The EXIT_PATCH record is the patch-RAM exit jalr; its PC is not a valid Whisper PC
  if (d.pc.pc_rdata != w_.pc.pc_rdata && patch_mode_ != EXIT_PATCH) {
    bridge_log(cvm::MEDIUM, "<{}> Whisper Step #{}: Resynch: PC={:#x}\n", d.cycle, step_, d.pc.pc_rdata);

    if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, d.cycle, 'p', 0, d.pc.pc_rdata, false, false, valid) || !valid) && FLAGS_whisper_client_check) {
      error("Hart {}: Failed to resynch PC\n", hart);
      return;
    }
  }

  for (const auto& gpr : d.gpr) {
    if (gpr.valid) {
      bridge_log(cvm::MEDIUM, "<{}> Whisper Step #{}: Resynch: X{}={:#x}\n", d.cycle, step_, gpr.rd_addr, gpr.rd_wdata);

      if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, d.cycle, 'r', gpr.rd_addr, gpr.rd_wdata, false, false, valid) || !valid) && FLAGS_whisper_client_check) {
        error("Hart {}: Failed to resynch GPR\n", hart);
        return;
      }
    }
  }

  for (const auto& fpr : d.fpr) {
    if (fpr.valid) {
      bridge_log(cvm::MEDIUM, "<{}> Whisper Step #{}: Resynch: F{}={:#x}\n", d.cycle, step_, fpr.frd_addr, fpr.frd_wdata);

      if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, d.cycle, 'f', fpr.frd_addr, fpr.frd_wdata, false, false, valid) || !valid) && FLAGS_whisper_client_check) {
        error("Hart {}: Failed to resynch FP\n", hart);
        return;
      }
    }
  }

  if (d.mem_write.valid) {
    uint64_t pa = translate(hart, d.mem_write.va, w_.priv, memclass_t::write);
    if (FLAGS_memattr_check && d.mem_write.page4kX && (!is_vector(d.disasm)) && patch_mode_ == NO_PATCH) {
      // Split 4KB page-crossing write: send first page with first attr, then second page with second attr
      uint64_t page_size = 0x1000; // 4KB page
      uint64_t page_offset = pa & (page_size - 1);
      unsigned total_size = d.mem_write.size; // size is already in bytes
      unsigned first_page_bytes = page_size - page_offset;
      if (first_page_bytes > total_size)
        first_page_bytes = total_size;
      unsigned second_page_bytes = total_size - first_page_bytes;

      // First page part - lower bytes (attr already set with offset 0 in post_step_dut)
      uint64_t first_data = d.mem_write.data & ((1ULL << (first_page_bytes * 8)) - 1);
      bridge_log(cvm::MEDIUM, "<{}> Whisper Step #{}: Resynch: M[{:#x}]={:#x} (page1, size={})\n", d.cycle, step_, pa, first_data, first_page_bytes);
      poke_mem(hart, d.cycle, pa, first_page_bytes, first_data, false, false);

      // Second page part - upper bytes (if any, attr already set with offset 1 in post_step_dut)
      if (second_page_bytes > 0) {
        uint64_t second_pa = (pa & ~(page_size - 1)) + page_size; // Next page boundary
        uint64_t second_data = (d.mem_write.data >> (first_page_bytes * 8)) & ((1ULL << (second_page_bytes * 8)) - 1);
        bridge_log(cvm::MEDIUM, "<{}> Whisper Step #{}: Resynch: M[{:#x}]={:#x} (page2, size={})\n", d.cycle, step_, second_pa, second_data, second_page_bytes);
        poke_mem(hart, d.cycle, second_pa, second_page_bytes, second_data, false, false);
      }
    } else {
      bridge_log(cvm::MEDIUM, "<{}> Whisper Step #{}: Resynch: M[{:#x}]={:#x}\n", d.cycle, step_, pa, d.mem_write.data);
      poke_mem(hart, d.cycle, pa, d.mem_write.size, d.mem_write.data, false, false);
    }
  }

  for (auto& csr : d.csr) {
    if (csr.valid) {
      resynch_csr_ = true;
      // Special case: Resynch for topei cases
      if (csr.csr_addr == stopei.address || csr.csr_addr == vstopei.address || csr.csr_addr == mtopei.address) {
        topei_resynch(hart, d, csr);
        continue;
      }
      bridge_log(cvm::MEDIUM, "<{}> Whisper Step #{}: Resynch: C[{:#x}]={:#x}\n", d.cycle, step_, csr.csr_addr, get_csr(hart, src_t::dut, csr.csr_addr));

      if ((hypervisor_csr_map_.find(csr.csr_addr) != hypervisor_csr_map_.end()) && (!hyp_enabled())) {
        continue;
      } else {
        if (std::any_of(interrupt_csrs_to_resynch_.begin(), interrupt_csrs_to_resynch_.end(),
                        [&csr](csr_base* c) { return c->address == csr.csr_addr; })) {
          // only resynch the destination register, do not change the CSRs
        } else {
          if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, d.cycle, 'c', csr.csr_addr, get_csr(hart, src_t::dut, csr.csr_addr), false, false, valid)) && FLAGS_whisper_client_check) {
            error("Hart {}: Failed to resynch CSRs\n", hart);
            return;
          }
        }
      }
    }
  }
}

void bridge::topei_resynch(hart_id_t hart, const rv_instr_t& d, const csr_t& csr) {
  // The claim was replayed on the file in the order the DUT reported.
  if (imsic_claim_order_resolved_)
    return;
  bridge_log(cvm::MEDIUM, "<{}> topei resynch\n", d.cycle);

  // First, replay the csr operation to claim the same old MSI IID as DUT
  uint64_t data = 0;
  uint64_t count = 0;
  while ((!d.gpr.empty() && (data != (d.gpr[0].rd_wdata))) && (count < FLAGS_topei_claim_threshold)) {
    peek_resource(hart, 'c', csr.csr_addr, data);
    poke_resource(hart, d.cycle, 'c', csr.csr_addr, data);
    count++;
    bridge_log(cvm::MEDIUM, "<{}> Whisper Step #{}: Resynch: topei claim csr:{:#x} w.data={:#x} d.data={:#x}\n", d.cycle, step_, csr.csr_addr, data, d.gpr[0].rd_wdata);
  }

  // Then, inject the in-flight new MSI IIDs to get the state identical to DUT
  for (const auto& m : msi_) {
    bridge_log(cvm::MEDIUM, "<{}> Whisper Step #{}: Resynch: Mpoke[{:#x}]={:#x}\n", d.cycle, step_, m.pa, m.data);
    poke_mem(hart, d.cycle, m.pa, m.size, m.data, false, false);
    process_imsic_msi(hart, m);
  }
}

void bridge::resynch(hart_id_t hart, const rv_instr_group_t& d) {
  bool valid = false;
  for (auto& csr : d.csrs) {
    if (csr.valid) {
      bridge_log(cvm::MEDIUM, "<{}> Whisper Step #{}: Resynch: C[{:#x}]={:#x}\n", d.cycle, step_, csr.csr_addr,
                 csr.csr_wdata);

      if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, d.cycle, 'c', csr.csr_addr, csr.csr_wdata, false, false, valid)) && FLAGS_whisper_client_check) {
        error("Hart {}: Failed to resynch CSRs\n", hart);
        return;
      }
    }
  }
}

// Process mem accesses - load resolves
void bridge::process_dut_mcm_read(hart_id_t hart, mem_t& m, bool cache) {
  if (end_mcm_)
    return;

  if (m.tag != 0)
    mcm_read_by_tag_[m.tag] = {m.pa, m.size};

  if (FLAGS_cosim_period > 0) {
    if (mcm_orders_.find(m.tag) == mcm_orders_.end()) {
      print(cvm::HIGH, "process_dut_mcm_read: [Hart={} adding tag={} to mcm_orders\n", hart, m.tag);
      mcm_orders_.insert(std::pair<uint64_t, int>(m.tag, 1));
    }
  }

  if (debug_mode_ || (m.pa >= sep_base_ && ((m.pa + m.size) < sep_end_))) {
    if (m.v_ext) {
      // For vector operations, use data_vec and split into chunks
      std::vector<uint64_t> data_chunks = create_dword_vec(m.data_vec);

      // Calculate how many 8-byte chunks we need based on actual size
      size_t num_chunks = (m.size + 7) / 8; // Round up division

      for (size_t i = 0; i < num_chunks && i < data_chunks.size(); ++i) {
        uint64_t chunk_addr = m.pa + (i * 8);
        uint8_t chunk_size = std::min(8, (int)(m.size - i * 8));
        if (chunk_size > 0) {
          poke_mem(hart, m.cycle, chunk_addr, chunk_size, data_chunks[i], false, false);
        }
      }
    } else {
      poke_mem(hart, m.cycle, m.pa, m.size, m.data, false, false);
    }
  }

  issue_whisper_mcm_read(hart, m, cache);
}

// Process mem accesses - store inserts
void bridge::process_dut_mcm_insert(hart_id_t hart, mem_t& m) {
  if (end_mcm_)
    return;

  bool valid = false;
  if (FLAGS_cosim_period > 0) {
    if (mcm_orders_.find(m.tag) == mcm_orders_.end()) {
      print(cvm::HIGH, "process_dut_mcm_insert: [Hart={} adding tag={} to mcm_orders\n", hart, m.tag);
      mcm_orders_.insert(std::pair<uint64_t, int>(m.tag, 1));
    }
  }
  if (m.v_ext) {
    std::vector<uint64_t> data_vec = create_dword_vec(m.data_vec);
    if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmVecInsertRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, m.cycle, m.tag, m.pa, m.size, data_vec, m.elem_idx, m.field, valid) || !valid) && FLAGS_whisper_client_check) {
      error("Hart {}: Failed mcm load insert\n", hart);
      return;
    }
  } else {
    if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmInsertRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, m.cycle, m.tag, m.pa, m.size, m.data, m.elem_idx, m.field, valid) || !valid) && FLAGS_whisper_client_check) {
      error("Hart {}: Failed mcm load insert\n", hart);
      return;
    }
  }

  bridge_log(cvm::HIGH, "<{}> mcm_insert [valid={}, tag={}, addr={:#x}, size={}, data={:#x}]\n",
             m.cycle, valid, m.tag, m.pa, m.size, m.data);
}

// Process mem accesses - store bypass_writes
void bridge::process_dut_mcm_bypass(hart_id_t hart, mem_t& m, bool cache) {
  if (end_mcm_)
    return;

  bool valid = false;
  if (FLAGS_cosim_period > 0) {
    if (mcm_orders_.find(m.tag) == mcm_orders_.end()) {
      print(cvm::HIGH, "process_dut_mcm_bypass: [Hart={} adding tag={} to mcm_orders\n", hart, m.tag);
      mcm_orders_.insert(std::pair<uint64_t, int>(m.tag, 1));
    }
  }

  // Route AMOCAS.Q (>8B) through the vec bypass path; cbo.zero stays scalar.
  if (m.v_ext || (m.amo && m.size > 8)) {
    std::vector<uint64_t> data_vec = create_dword_vec(m.data_vec);
    if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmVecBypassRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, m.cycle, m.tag, m.pa, m.size, data_vec, m.elem_idx, m.field, cache, m.error, valid) || !valid) && FLAGS_whisper_client_check) {
      error("Hart {}: Failed mcm store bypass\n", hart);
      return;
    }
  } else {
    if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmBypassRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, m.cycle, m.tag, m.pa, m.size, m.data, m.elem_idx, m.field, cache, m.error, valid) || !valid) && FLAGS_whisper_client_check) {
      error("Hart {}: Failed mcm store bypass\n", hart);
      return;
    }
  }

  // Disable MCM when tohost is written through mcm bypass
  if (m.pa == FLAGS_tohost && m.data == 0x1) {
    end_mcm_ = true;
  }

  bridge_log(cvm::HIGH, "<{}> mcm_bypass [valid={}, tag={}, vec={}, addr={:#x}, size={}, data={:#x}, cache={}, error={}]\n",
             m.cycle, valid, m.tag, m.v_ext, m.pa, m.size, m.data, cache, m.error);
}

// Process mem accesses - store drains
void bridge::process_dut_mcm_write(hart_id_t hart, mem_cl_t& m) {
  if (end_mcm_)
    return;

  uint8_t data[64] = {0};
  for (unsigned i = 0; i < 64; i++) {
    data[i] = (uint8_t)((m.data >> (i * 8)) & std::bitset<512>(0xff)).to_ulong();
  }
  // A dropped drain discards its stores, so the line must keep its pre-drain
  // value in whisper after the merge-buffer bookkeeping.
  const bool restore_line = m.dropped && FLAGS_mcm_restore_dropped_drain;
  std::vector<std::pair<uint64_t, uint64_t>> saved_dwords;
  if (restore_line) {
    for (unsigned dw = 0; dw < 8; dw++) {
      if (((m.mask >> (dw * 8)) & 0xff) == 0)
        continue;
      uint64_t addr = m.pa + dw * 8;
      uint64_t value = 0;
      bool peek_valid = false;
      if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, 'm', addr, value, peek_valid) || !peek_valid) && FLAGS_whisper_client_check) {
        error("Hart {}: Failed to peek memory {:#x} before dropped mcm store drain\n", hart, addr);
        return;
      }
      saved_dwords.emplace_back(addr, value);
    }
  }

  bool valid = false;
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmWriteRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, m.cycle, m.pa, 64, data, m.mask, m.error, valid) || !valid) && FLAGS_whisper_client_check) {
    error("Hart {}: Failed mcm store drain\n", hart);
    return;
  }

  for (const auto& [addr, value] : saved_dwords) {
    bool poke_valid = false;
    if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeMemRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, m.cycle, 'm', addr, 8, value, true, false, poke_valid) || !poke_valid) && FLAGS_whisper_client_check) {
      error("Hart {}: Failed to restore memory {:#x} after dropped mcm store drain\n", hart, addr);
      return;
    }
  }
  if (restore_line)
    bridge_log(cvm::MEDIUM, "<{}> mcm_write dropped, whisper line restored [addr={:#x}, mask={:016x}, dwords={}]\n",
               m.cycle, m.pa, m.mask, saved_dwords.size());

  std::string log_str = fmt::format("<{}> mcm_write [valid={}, addr={:#x}, mask={:016x}, error={}, data=", m.cycle, valid, m.pa, m.mask, m.error);
  for (int i = 63; i >= 0; i--)
    log_str += fmt::format("{:02x}", data[i]);
  log_str += fmt::format("]\n");
  bridge_log(cvm::HIGH, fmt::to_string(log_str));
}

// Process inst fetches
void bridge::process_dut_mcm_ifetch(hart_id_t hart, mem_t& m) {
  if (end_mcm_)
    return;

  bool valid = false;

  if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmIFetchRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, m.cycle, m.pa, valid)) {
    error("Hart {}: Failed mcm ifetch\n", hart);
    return;
  }
  bridge_log(cvm::HIGH, "<{}> mcm_ifetch [valid={}, addr={:#x}]\n", m.cycle, valid, m.pa);
}

// Process inst evicts
void bridge::process_dut_mcm_ievict(hart_id_t hart, mem_t& m) {
  if (end_mcm_)
    return;

  bool valid = false;

  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmIEvictRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, m.cycle, m.pa, valid) || !valid) && FLAGS_whisper_client_check) {
    error("Hart {}: Failed mcm ievict\n", hart);
    return;
  }

  bridge_log(cvm::HIGH, "<{}> mcm_ievict [valid={}, addr={:#x}]\n", m.cycle, valid, m.pa);
}

uint64_t bridge::translate(hart_id_t hart, uint64_t va, uint8_t priv, memclass_t memclass) {
  uint64_t pa = va;

  if (priv == M)
    return pa;

  bool valid = false;
  bool r = (memclass == memclass_t::read);
  bool w = (memclass == memclass_t::write);
  bool x = (memclass == memclass_t::fetch);
  bool sup = (priv == HS);

  if (twoStage_ == true)
    sup = false;

  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperTranslateRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, va, r, w, x, twoStage_, sup, pa, valid) || !valid) && FLAGS_whisper_client_check) {
    error("Hart {}: Failed VA translation\n", hart);
    return -1;
  }
  return pa;
}

// LS Translation check
void bridge::translation_check(hart_id_t hart, const rv_instr_t& d, whisper_state_t& w) {

  if (!FLAGS_translation_check)
    return;

  if (d.mem_va == 0)
    return;

  uint64_t pa;
  uint64_t va = d.mem_va;
  uint64_t bit57 = va & (1ull << 56);
  va &= ((1ull << 57) - 1); // Clear all bits to the left of 57th bit
  if (bit57) {
    va |= (~0ull) << 57;
  } // sign extend the 57th bit to [63:58]

  // Conditions for two stage translation
  // When V = 1
  if (w.priv_mode == VU)
    twoStage_ = true;

  //  All flavours of Hypervisor Loads and Stores
  if ((w.opcode & 0x7f) == 0x73) {
    // lower 7 bit opcode , upper 4 bits of funct7 and funct3 to differentiate from HFENCE and HINVAL
    if (((w.opcode & 0xf0000000) == 0x60000000) && ((w.opcode & 0x7000) == 0x4000))
      twoStage_ = true;
  }

  // 3.) When MPRV = 1 and MPV = 1 (Table 9.5 in Hypervisor spec)
  if (mprv_ == 1 & mpv_ == 1)
    twoStage_ = true;

  if ((mprv_ == 1) && w.priv_mode == 3)
    pa = translate(hart, va, mpp_, memclass_t::read);
  else
    pa = translate(hart, va, w.priv_mode, memclass_t::read);

  if (pa != d.mem_pa) {
    print(cvm::NONE, "<{}> Whisper Step #{}: [Hart={}, Mode={}, Tag={}, PC={:#x}, VA={:#x}, RTL-PA={:#x}, ISS-PA={:#x}]\n", w.time, step_ - 1, hart, w.priv_mode, w.tag, w.pc, d.mem_va, d.mem_pa, pa);
    if (!(is_vector(d.disasm) && disable_pa_check_vec(hart))) {
      error("Hart {}: PA MISMATCH !! :\n", hart);
      return;
    };
  } else {
    bridge_log(cvm::MEDIUM, "<{}> Whisper Step #{}: [Hart={}, Mode={}, Tag={}, PC={:#x}, VA={:#x}, PA={:#x}]\n", w.time, step_ - 1, hart, w.priv_mode, w.tag, w.pc, d.mem_va, pa);
  }
}

// Interrupts
void bridge::process_dut_nmi(hart_id_t hart, rv_nmi_t& n) {
  bridge_log(cvm::MEDIUM, "<{}> NMI: Hart {} valid: {} cause: {}\n", n.cycle, hart, n.valid, n.cause);

  nmi_ = n;
  if (n.valid) {
    poke_nmi(hart, n.cycle, n.cause);
    defer_nmi(hart, n.cycle, nmip_.to_ullong());
  } else
    clear_nmi(hart, n.cycle, n.cause);

  bridge_log(cvm::MEDIUM, "<{}> Hart {} NMI state: {:#x}\n", n.cycle, hart, n.valid, nmip_.to_ullong());
}

std::string bridge::to_string(rv_intr_t& i) {
  std::string mip_str;
  auto append = [&](size_t k, std::string_view v) {
    if (k == DEBUG)
      return;
    if (i.mip_set[k])
      mip_str += fmt::format("{}+,", v);
    else if (i.mip_clr[k])
      mip_str += fmt::format("{}-,", v);
    else if (i.mip[k])
      mip_str += fmt::format("{},", v);
  };
  for (const auto& [k, v] : intr_to_string)
    append(static_cast<size_t>(k), v);
  for (const auto& [k, v] : custom_intr_to_string)
    append(k, v);
  return mip_str;
}

void bridge::process_dut_interrupt(hart_id_t hart, rv_intr_t& i) {
  // Store for tracking
  mip_ = i.mip;
  dut_mip_ = i.mip;
  if (i.seip)
    dut_mip_.set(SEI);
  hw_mip_ = i.hw ? i.mip : hw_mip_;
  e_mip_ = (i.mip[MEI] << MEI) | ((i.mip[SEI] | i.seip) << SEI);

  auto ull = mip_.to_ullong();
  for (uint32_t count = 0; ull > 0; ull >>= 1, count++) {
    if (ull & 1) {
      whisper_mip_age_.erase(count);
      whisper_mip_clr_age_.erase(count);
    }
    if (i.mip_set[count])
      dut_mip_age_[count] = 1;
  }
  ull = i.mip_clr.to_ullong();
  for (uint32_t count = 0; ull > 0; ull >>= 1, count++) {
    if (i.mip_clr[count])
      dut_mip_clr_age_[count] = 1;
  }

  // ================================================================================================================
  // RVTOOLS-4557: These interrupts when asserted from a HW source cannot be cleared by software write(CSRRW/CSRRC)
  // They will be cleared by MMR writes.
  // Thus any CSRRW/CSRRC to MIP needs to be poked to whisper
  std::bitset<64> non_std_intr = 0;
  for (auto ir : {uint64_t(LO_PRI_RASI), uint64_t(HI_PRI_RASI), uint64_t(i.buserr_bit), uint64_t(C_HWAI)}) {
    if (i.mip_clr[ir] && !i.hw) {
      sw_intr_clear_cycle_[ir] = i.core_cycle;
    }
    if (i.mip_set[ir] && sw_intr_clear_cycle_[ir] == (i.core_cycle - 1)) {
      bridge_log(cvm::HIGH, "<{}> MIP[{}] SW cleared in the last cycle, HW asserted in this cycle. Poking to Whisper.\n", i.cycle, ir);
      non_std_intr |= std::bitset<64>(1ULL << ir);
    }
  }
  if (non_std_intr.to_ullong() != 0)
    poke_non_standard_interrupt(hart, i.cycle, non_std_intr, i.intr_during_ucode);
  // ================================================================================================================

  // Hardware never clears LCOFIP, so a clear of that bit is a software write
  // whatever the packet-level hw tag says: the tag is set by any hardware
  // change in the same packet, such as a timer set retiring with the csrrc.
  // A software clear retiring inside the counter-overflow propagation window
  // is stepped in Whisper before the delayed OF poke re-asserts the bit
  // there, while the DUT applied the hardware set first. Whisper follows the DUT.
  if (i.mip_clr[LCOFI]) {
    peek_mip(hart, i.cycle, tmp_mip_prev_);
    if (tmp_mip_prev_[LCOFI]) {
      bridge_log(cvm::MEDIUM, "<{}> LCOFI SW clear ordered after delayed OF poke, clearing in Whisper: mip={}\n", i.cycle, to_string(i));
      tmp_mip_latest_ = tmp_mip_prev_;
      tmp_mip_latest_.reset(LCOFI);
      poke_mip(hart, i.cycle, tmp_mip_latest_);
      check_mip_change(tmp_mip_prev_, tmp_mip_latest_);
      check_and_defer_interrupt(hart, i.cycle, tmp_mip_latest_, i.intr_during_ucode);
    }
  }

  // Handling needed only for hw interrupts
  if (!i.hw)
    return;
  // With LCOFIP the only change in the packet, the hw tag can only have come
  // from the LCOFIP bit itself, which is a harness attribution fault.
  if (i.mip_clr[LCOFI] && i.mip_clr.count() == 1 && i.mip_set.none() && !i.seip_set && !i.seip_clr)
    error("Hart {}: LCOFI can only be cleared by software write (not HW)\n", hart);

  // Handle each interrupt category
  // External
  if (i.mip_set[MEI] || i.mip_set[SEI] || i.mip_set[VSEI] || i.mip_set[SGEI] || i.seip_set) {
    bridge_log(cvm::MEDIUM, "<{}> External interrupt set: mip={} seip={}\n", i.cycle, to_string(i), i.seip ? 1 : 0);
    // Nothing to do here since the external interrupt was visible to whisper in process_dut_imsic_msi
  }

  // Timer
  if (i.mip_set[MTI] || i.mip_set[STI] || i.mip_set[VSTI]) {
    bridge_log(cvm::MEDIUM, "<{}> Timer interrupt set: mip={}\n", i.cycle, to_string(i));
    // Nothing to do here since the timer interrupt was visible to whisper in process_dut_timer
  }

  // Default behavior is to poke the time csr to handle timer interrupts
  // But +poke_mip_timer can override to poke mip bits instead
  if (FLAGS_poke_mip_timer && (i.mip_clr[MTI] || i.mip_clr[STI] || i.mip_clr[VSTI])) {
    bridge_log(cvm::MEDIUM, "<{}> Timer interrupt cleared: mip={} time={:#x}\n", i.cycle, to_string(i), i.mtime);
    poke_mip(hart, i.cycle, mip_);
  }

  // Counter overflow i.e LCOFI are handled by poke OF bit of MHPMEVENT3-10 CSRs
  if (i.mip_set[LCOFI]) {
    bridge_log(cvm::MEDIUM, "<{}> LCOFI set: mip={}\n", i.cycle, to_string(i));
  }
  if (i.mip_clr[LCOFI])
    bridge_log(cvm::MEDIUM, "<{}> LCOFI cleared: mip={}\n", i.cycle, to_string(i));

  // Local - use dynamic bus error interrupt bit position instead of hardcoded BUS_ERRI
  uint8_t buserr_bit = i.buserr_bit; // Get dynamic bit position
  if (i.mip_set[buserr_bit] || i.mip_set[C_HWAI] || i.mip_set[LO_PRI_RASI] || i.mip_set[HI_PRI_RASI] || i.mip_set[C_ENTROPY]) {
    bridge_log(cvm::MEDIUM, "<{}> Local interrupt set: mip={} buserr_bit={}\n", i.cycle, to_string(i), buserr_bit);

    std::bitset<64> non_std_mip_bits = 0;
    for (const size_t bit : std::array<size_t, 5>{buserr_bit, C_HWAI, LO_PRI_RASI, HI_PRI_RASI, C_ENTROPY}) {
      non_std_mip_bits[bit] = i.mip_set[bit];
    }
    poke_non_standard_interrupt(hart, i.cycle, non_std_mip_bits, i.intr_during_ucode);
  }
}

void bridge::process_dut_timer(hart_id_t hart, rv_intr_t& i) {
  // Default behavior is to poke the time csr to handle timer interrupts
  // But +poke_mip_timer can override to poke mip bits instead
  if (FLAGS_poke_mip_timer) {
    poke_mip(hart, i.cycle, mip_);
  } else {
    peek_mip(hart, i.cycle, tmp_mip_prev_);
    if (i.size < 8) {
      uint64_t w_data;
      peek_resource(hart, 'c', time_.address, w_data);
      w_data = (w_data >> (i.size * 8)) << (i.size * 8);
      i.mtime = w_data | (i.mtime & ((1ull << (i.size * 8)) - 1));
    }
    // Poking Time CSR value to Whisper instead of MTIME value.
    if (i.stce_bit_clear) {
      // Get stimecmp value
      // Compare with time
      // If STIP condition met then but STCE is deasserted
      // Poke time csr to whisper in post step.
      poke_time_csr_post_step_ = true;
      bridge_log(cvm::MEDIUM, "<{}> Poking time csr to whisper in post step.\n", i.cycle);
      timer_state_ = i;
    } else
      poke_time_csr(hart, i.cycle, i.timeCsr, i.intr_during_ucode);
  }
}

void bridge::poke_time_csr(hart_id_t hart, uint64_t time, uint64_t time_csr, bool intr_during_ucode) {
  // Poke time csr to whisper
  // Check mip change and accordingly defer interrupt
  poke_resource(hart, time, 'c', time_.address, time_csr);
  peek_mip(hart, time, tmp_mip_latest_);
  check_mip_change(tmp_mip_prev_, tmp_mip_latest_);
  if (tmp_mip_prev_.to_ullong() != tmp_mip_latest_.to_ullong())
    check_and_defer_interrupt(hart, time, tmp_mip_latest_, intr_during_ucode);
}

void bridge::process_dut_mtip(hart_id_t hart, uint64_t cycle, bool mtip, bool intr_during_ucode) {
  bridge_log(cvm::MEDIUM, "<{}> MTIP: {}\n", cycle, static_cast<uint32_t>(mtip));
  std::bitset<64> mtip_bits = 1 << MTI;
  peek_mip(hart, cycle, tmp_mip_prev_);

  // The pin is the only observation of the timer clear on this path, so both edges
  // are applied at once and mip reads keep following the core. A trap the core
  // committed before the pin fell is re-raised for its step in pre-step.
  if (mtip)
    poke_mip(hart, cycle, tmp_mip_prev_ | mtip_bits);
  else
    poke_mip(hart, cycle, tmp_mip_prev_ & ~mtip_bits);
  peek_mip(hart, cycle, tmp_mip_latest_);
  check_mip_change(tmp_mip_prev_, tmp_mip_latest_);
  check_and_defer_interrupt(hart, cycle, tmp_mip_latest_, intr_during_ucode);
}

void bridge::process_counter_overflow(csr_t& c) {
  bridge_log(cvm::MEDIUM, "<{}> Counter overflow: {:#x}\n", c.cycle, c.csr_addr);
  peek_mip(c.hart, c.cycle, tmp_mip_prev_);
  uint64_t mhpmeventx;
  peek_resource(c.hart, 'c', c.csr_addr, mhpmeventx);
  mhpmeventx |= (1ULL << 63);
  poke_resource(c.hart, c.cycle, 'c', c.csr_addr, mhpmeventx);
  peek_mip(c.hart, c.cycle, tmp_mip_latest_);
  check_mip_change(tmp_mip_prev_, tmp_mip_latest_);
  check_and_defer_interrupt(c.hart, c.cycle, tmp_mip_latest_);
}

void bridge::poke_non_standard_interrupt(hart_id_t hart, uint64_t cycle, std::bitset<64> non_std_mip_bits, bool intr_during_ucode) {
  peek_mip(hart, cycle, mip_);
  tmp_mip_prev_ = mip_;
  poke_mip(hart, cycle, mip_ | non_std_mip_bits);
  tmp_mip_latest_ = mip_ | non_std_mip_bits;
  check_mip_change(tmp_mip_prev_, tmp_mip_latest_);
  check_and_defer_interrupt(hart, cycle, mip_ | non_std_mip_bits, intr_during_ucode);
}

void bridge::process_dut_imsic_msi(hart_id_t hart, mem_t& m) {
  msi_.push_back(m);
  // The in-flight records are closed first: the hold release reads from them
  // whether this MSI delivered the write that armed a held cause.
  release_imsic_guest_bypass(hart, m);
  release_imsic_file_bypass(hart, m);
  release_imsic_bypass_hold(m);
  note_imsic_file_msi(hart, m);
  process_imsic_msi(hart, m);
}

void bridge::process_imsic_bypass_bracket(hart_id_t hart, const imsic_bypass_bracket& bracket) {
  if (bracket.phase == imsic_bypass_bracket::phase_e::capture) {
    bool machine = false;
    imsic_file_bypass_visible_before_ = imsic_file_write_of_hart(hart, bracket.pa, bracket.data, machine) &&
                                        imsic_file_identity_visible(hart, bracket.cycle, machine, bracket.pa, static_cast<uint32_t>(bracket.data), false);
    peek_seip(hart, bracket.cycle, imsic_bypass_seip_before_);
    peek_mip(hart, bracket.cycle, imsic_bypass_mip_before_);
    return;
  }

  ++imsic_bypass_bracket_count_;
  const auto guest_in_flight = arm_imsic_guest_bypass(hart, bracket.cycle, bracket.pa, bracket.data);
  const bool delivered = pair_imsic_file_bypass(hart, bracket);
  std::bitset<64> w_mip;
  bool w_seip;
  peek_mip(hart, bracket.cycle, w_mip);
  peek_seip(hart, bracket.cycle, w_seip);
  check_mip_change(imsic_bypass_mip_before_, w_mip, imsic_bypass_seip_before_, w_seip, true);
  e_mip_ = (w_mip[MEI] << MEI) | ((w_mip[SEI] | w_seip) << SEI) | (w_mip[VSEI] << VSEI) | (w_mip[SGEI] << SGEI);
  bridge_log(cvm::MEDIUM, "<{}> IMSIC bypass: mip[MEI]={} mip[SEI]={} seip={}\n", bracket.cycle, w_mip[MEI], w_mip[SEI], w_seip);

  mip_ |= e_mip_;
  tmp_mip_prev_ = imsic_bypass_mip_before_;
  tmp_mip_prev_ |= (uint64_t{imsic_bypass_seip_before_} << SEI);
  tmp_mip_latest_ = (tmp_mip_prev_ | e_mip_);

  // Armed from the observed rise: a write the device ignores raises nothing and
  // is followed by no MSI to release it.
  const std::bitset<64> raised = e_mip_ & ~tmp_mip_prev_;
  for (size_t cause = 0; cause < raised.size(); ++cause) {
    if (raised.test(cause) && !imsic_bypass_held_mip_.test(cause))
      imsic_bypass_hold_origin_[cause] = {bracket.cycle, retire_count_};
  }
  imsic_bypass_held_mip_ |= raised;
  imsic_bypass_hold_armed_count_ += raised.count();
  if (guest_in_flight)
    imsic_guest_bypass_held_[*guest_in_flight] |= raised;
  if (raised.any())
    bridge_log(cvm::MEDIUM, "<{}> IMSIC bypass: holding {:#x} until MSI delivery\n", bracket.cycle, raised.to_ullong());

  const bool changed = (imsic_bypass_seip_before_ != w_seip) || (imsic_bypass_mip_before_.to_ullong() != w_mip.to_ullong());
  const bool deferred = changed && check_and_defer_interrupt(hart, bracket.cycle, mip_, false);
  // A held cause is deferred even while Whisper cannot take it yet, so a later
  // enable does not let Whisper lead the DUT.
  if (raised.any() && !deferred) {
    uint64_t w_defer_mip = 0;
    peek_deferred_interrupts(hart, w_defer_mip);
    defer_interrupt(hart, bracket.cycle, w_defer_mip);
  }

  // A write that raises a cause is covered by the hold above: the file had no
  // other identity to claim. A write that raises none is hidden behind a pending
  // cause or a disabled delivery, where a claim can take another identity.
  if (!delivered)
    track_imsic_file_bypass(hart, bracket, raised);
}

// A file drives the causes of its own level only: the machine file MEI, the
// supervisor file SEI, a guest file VSEI and SGEI. Within a level, the MSI of
// another write does not show the DUT the identity that raised a held cause,
// so a cause armed by a write still in flight stays held.
void bridge::release_imsic_bypass_hold(const mem_t& m) {
  if (imsic_bypass_held_mip_.none())
    return;

  const std::bitset<64> m_file_causes = std::bitset<64>{}.set(MEI);
  const std::bitset<64> s_file_causes = std::bitset<64>{}.set(SEI);
  const std::bitset<64> guest_file_causes = std::bitset<64>{}.set(VSEI).set(SGEI);
  const auto target = decode_imsic_addr(m.pa, FLAGS_pa_mask);
  std::bitset<64> file_causes = m_file_causes | s_file_causes | guest_file_causes;
  if (target && target->machine)
    file_causes = m_file_causes;
  else if (target)
    file_causes = target->guest_file == 0 ? s_file_causes : guest_file_causes;

  const std::bitset<64> released = imsic_bypass_held_mip_ & file_causes & ~imsic_bypass_hold_awaiting_msi();
  if (released.none())
    return;
  imsic_bypass_held_mip_ &= ~released;
  imsic_bypass_hold_msi_release_count_ += released.count();
  // The DUT observes the cause at MSI delivery, so the release is recorded as a
  // change at this point and the per-step rules hold it from here.
  mip_changed_since_last_step_ |= released;
  if (m.intr_during_ucode)
    intr_during_ucode_ |= released;
  for (size_t cause = 0; cause < released.size(); ++cause) {
    if (released.test(cause))
      bridge_log(cvm::MEDIUM, "<{}> IMSIC MSI: releasing held {} after {}\n", m.cycle, intr_name(cause), imsic_bypass_hold_age(cause, m.cycle));
  }
}

std::string bridge::imsic_bypass_hold_age(size_t cause, uint64_t cycle) const {
  const auto& origin = imsic_bypass_hold_origin_[cause];
  return fmt::format("{} cycles, {} retires", static_cast<int64_t>(cycle) - static_cast<int64_t>(origin.cycle), retire_count_ - origin.retire);
}

// Reached with a cause still held when the DUT has it pending from another
// identity while the arming write is in flight, or when the MSI arrived ahead
// of the issuer's Comp bypass, so that no MSI release ran for it.
void bridge::release_imsic_bypass_hold_on_take(uint64_t cycle, uint64_t cause) {
  if (cause >= 64 || !imsic_bypass_held_mip_.test(cause))
    return;
  imsic_bypass_held_mip_.reset(cause);
  for (auto& bypass : imsic_file_bypass_)
    bypass.held.reset(cause);
  for (auto& held : imsic_guest_bypass_held_)
    held.reset(cause);
  ++imsic_bypass_hold_taken_release_count_;
  bridge_log(cvm::MEDIUM, "<{}> IMSIC bypass: held {} released because the DUT took it, not by MSI delivery, after {}\n", cycle, intr_name(cause), imsic_bypass_hold_age(cause, cycle));
}

std::bitset<64> bridge::imsic_bypass_hold_awaiting_msi() const {
  std::bitset<64> awaiting;
  for (const auto& bypass : imsic_file_bypass_)
    awaiting |= bypass.held;
  for (const auto& held : imsic_guest_bypass_held_)
    awaiting |= held;
  return awaiting;
}

// A guest-file write changes no mip bit unless hgeie or hstatus.VGEIN selects
// that file, so the mip-based hold above does not cover hgeip or vstopei.
std::optional<uint32_t> bridge::imsic_guest_file_of_hart(hart_id_t hart, uint64_t cycle, uint64_t pa) {
  const auto target = decode_imsic_addr(pa, FLAGS_pa_mask);
  if (!target || target->machine || target->guest_file == 0 || target->guest_file >= imsic_guest_bypass_pending_.size())
    return std::nullopt;
  if (static_cast<uint64_t>(target->core_id) != static_cast<uint64_t>(hart)) {
    bridge_log(cvm::MEDIUM, "<{}> IMSIC guest file {} of hart {} not tracked by hart {} [pa={:#x}]\n", cycle, target->guest_file, target->core_id, hart, pa);
    return std::nullopt;
  }
  return target->guest_file;
}

// The bypass report of a store can trail the MSI of the same store. Whisper is
// then not ahead of the DUT and no later MSI would close the window, so a
// bypass that matches a recent unpaired MSI to the same file is not armed.
// The origin is that of the oldest entry: a later write cannot extend an entry
// that no MSI will release. The guest file is returned for a write counted in
// flight, whose MSI is the one that shows the DUT a cause it raises.
std::optional<uint32_t> bridge::arm_imsic_guest_bypass(hart_id_t hart, uint64_t cycle, uint64_t pa, uint64_t data) {
  const auto file = imsic_guest_file_of_hart(hart, cycle, pa);
  if (!file)
    return std::nullopt;
  const uint32_t guest_file = *file;
  imsic_guest_bypass_in_flight(cycle);
  const auto ahead = std::find_if(imsic_msi_ahead_.begin(), imsic_msi_ahead_.end(), [guest_file, data](const imsic_msi_ahead_t& msi) {
    return msi.guest_file == guest_file && msi.data == static_cast<uint32_t>(data);
  });
  if (ahead != imsic_msi_ahead_.end()) {
    ++imsic_guest_bypass_msi_ahead_count_;
    bridge_log(cvm::MEDIUM, "<{}> IMSIC bypass: guest file {} write already delivered by MSI {} cycles, {} retires earlier, not in flight [pa={:#x} data={:#x}]\n", cycle,
               guest_file, static_cast<int64_t>(cycle) - static_cast<int64_t>(ahead->cycle), retire_count_ - ahead->retire, pa, data);
    imsic_msi_ahead_.erase(ahead);
    return std::nullopt;
  }
  if (imsic_guest_bypass_pending_[guest_file]++ == 0)
    imsic_guest_bypass_origin_[guest_file] = {cycle, retire_count_};
  ++imsic_guest_bypass_armed_count_;
  bridge_log(cvm::MEDIUM, "<{}> IMSIC bypass: guest file {} write in flight until MSI delivery [pa={:#x} pending={}]\n", cycle, guest_file, pa,
             imsic_guest_bypass_pending_[guest_file]);
  return guest_file;
}

void bridge::release_imsic_guest_bypass(hart_id_t hart, const mem_t& m) {
  const auto file = imsic_guest_file_of_hart(hart, m.cycle, m.pa);
  if (!file)
    return;
  const uint32_t guest_file = *file;
  imsic_guest_bypass_in_flight(m.cycle);
  if (imsic_guest_bypass_pending_[guest_file] == 0) {
    imsic_msi_ahead_.push_back({guest_file, static_cast<uint32_t>(m.data), m.cycle, retire_count_});
    bridge_log(cvm::MEDIUM, "<{}> IMSIC MSI: guest file {} write with no bypass in flight\n", m.cycle, guest_file);
    return;
  }
  // The writes to a guest file are tracked as a count, so the causes they hold
  // are given up at the MSI that leaves none in flight.
  if (--imsic_guest_bypass_pending_[guest_file] == 0)
    imsic_guest_bypass_held_[guest_file].reset();
  ++imsic_guest_bypass_msi_release_count_;
  const auto& origin = imsic_guest_bypass_origin_[guest_file];
  bridge_log(cvm::MEDIUM, "<{}> IMSIC MSI: guest file {} write delivered after {} cycles, {} retires [pending={}]\n", m.cycle, guest_file,
             static_cast<int64_t>(m.cycle) - static_cast<int64_t>(origin.cycle), retire_count_ - origin.retire, imsic_guest_bypass_pending_[guest_file]);
}

// A write whose MSI is never observed, and an MSI that no bypass report
// follows, are dropped after the same retire window that bounds the other
// interrupt resynchs. The window is evaluated at every guest-file bypass, MSI
// and mismatching read, so neither outlives it.
std::bitset<64> bridge::imsic_guest_bypass_in_flight(uint64_t cycle) {
  expire_imsic_msi_ahead();
  std::bitset<64> in_flight;
  for (size_t guest_file = 0; guest_file < imsic_guest_bypass_pending_.size(); ++guest_file) {
    if (imsic_guest_bypass_pending_[guest_file] == 0)
      continue;
    const auto& origin = imsic_guest_bypass_origin_[guest_file];
    if (retire_count_ - origin.retire >= FLAGS_mip_resynch_threshold) {
      bridge_log(cvm::MEDIUM, "<{}> IMSIC bypass: guest file {} write expired without MSI delivery after {} cycles, {} retires\n", cycle, guest_file,
                 static_cast<int64_t>(cycle) - static_cast<int64_t>(origin.cycle), retire_count_ - origin.retire);
      imsic_guest_bypass_pending_[guest_file] = 0;
      ++imsic_guest_bypass_expired_count_;
      imsic_guest_bypass_held_[guest_file].reset();
      continue;
    }
    in_flight.set(guest_file);
  }
  return in_flight;
}

// A seteipnum write only adds a pending identity, so an in-flight write can
// only make Whisper lead the DUT: extra hgeip bits of in-flight files, or, for
// the file VGEIN selects, a higher-priority (lower) vstopei identity or a
// vstopi that reports the external interrupt where the DUT reports another
// interrupt, none, or the external interrupt at a lower priority.
bool bridge::imsic_guest_bypass_resynch(hart_id_t hart, uint32_t csr_addr, bool virt, uint64_t dut_val, uint64_t iss_val, uint64_t cycle) {
  if (virt && csr_addr == stopei.address)
    csr_addr = vstopei.address;
  if (virt && csr_addr == stopi.address)
    csr_addr = vstopi.address;
  if (csr_addr != hgeip.address && csr_addr != vstopei.address && csr_addr != vstopi.address)
    return false;
  const std::bitset<64> in_flight = imsic_guest_bypass_in_flight(cycle);
  if (in_flight.none())
    return false;

  bool whisper_leads = false;
  if (csr_addr == hgeip.address) {
    const uint64_t iss_only = iss_val & ~dut_val;
    whisper_leads = (dut_val & ~iss_val) == 0 && iss_only != 0 && (iss_only & ~in_flight.to_ullong()) == 0;
  } else {
    bool valid;
    uint64_t w_hstatus = 0;
    if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, 'c', hstatus.address, w_hstatus, valid))
      return false;
    const uint32_t vgein = (w_hstatus >> 12) & 0x3f;
    if (vgein == 0 || !in_flight.test(vgein))
      return false;
    if (csr_addr == vstopei.address) {
      const uint64_t dut_identity = (dut_val >> 16) & 0x7ff;
      const uint64_t iss_identity = (iss_val >> 16) & 0x7ff;
      whisper_leads = iss_identity != 0 && (dut_identity == 0 || iss_identity < dut_identity);
    } else {
      const uint64_t dut_iid = (dut_val >> 16) & 0xfff;
      const uint64_t iss_iid = (iss_val >> 16) & 0xfff;
      const uint64_t dut_iprio = dut_val & 0xff;
      const uint64_t iss_iprio = iss_val & 0xff;
      whisper_leads = iss_iid == SEI && (dut_iid != SEI || iss_iprio < dut_iprio);
    }
  }
  if (!whisper_leads)
    return false;
  ++imsic_guest_bypass_resynch_count_;
  bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[imsic_guest_bypass_in_flight] [csr_addr={:#x} dut={:#x} iss={:#x} in_flight={:#x}]\n", cycle, csr_addr,
             dut_val, iss_val, in_flight.to_ullong());
  return true;
}

void bridge::expire_imsic_msi_ahead() {
  std::erase_if(imsic_msi_ahead_, [this](const imsic_msi_ahead_t& msi) { return retire_count_ - msi.retire >= FLAGS_mip_resynch_threshold; });
}

// Only a seteipnum_le write to the machine or supervisor file of this hart
// sets the pending bit of the identity that the store data names.
bool bridge::imsic_file_write_of_hart(hart_id_t hart, uint64_t pa, uint64_t data, bool& machine) const {
  constexpr uint64_t file_offset_mask = 0xfff;
  constexpr uint64_t identity_max = 0x7ff;
  const auto target = decode_imsic_addr(pa, FLAGS_pa_mask);
  if (!target || target->guest_file != 0 || static_cast<uint64_t>(target->core_id) != static_cast<uint64_t>(hart))
    return false;
  if ((pa & file_offset_mask) != 0 || data == 0 || data > identity_max)
    return false;
  machine = target->machine;
  return true;
}

// The topei register is the only view of the file: a read returns the
// highest-priority pending-and-enabled identity and a write claims it.
// Identities of higher priority are claimed to reach the one in question and
// are set pending again through seteipnum, which leaves the file as it was
// except for a withdrawn identity.
bool bridge::imsic_file_identity_visible(hart_id_t hart, uint64_t cycle, bool machine, uint64_t pa, uint32_t identity, bool withdraw) {
  const uint64_t topei_addr = machine ? mtopei.address : stopei.address;
  std::vector<uint32_t> claimed;
  bool visible = false;
  while (!visible) {
    uint64_t top = 0;
    bool valid = false;
    // A rejected peek carries no file state to act on.
    if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, 'c', topei_addr, top, valid) || !valid)
      break;
    const uint32_t top_identity = static_cast<uint32_t>((top >> 16) & 0x7ff);
    if (top_identity == 0 || top_identity > identity || (!claimed.empty() && top_identity <= claimed.back()))
      break;
    visible = top_identity == identity;
    if (visible && !withdraw)
      break;
    poke_resource(hart, cycle, 'c', topei_addr, top);
    if (!visible)
      claimed.push_back(top_identity);
  }
  for (const uint32_t higher : claimed)
    poke_mem(hart, cycle, pa, 4, higher, false, false);
  return visible;
}

// The bypass report of a store can trail its MSI. The DUT file and, through
// the MSI poke, the Whisper file then hold the identity already, so an
// identity that this bypass sets pending again was claimed in between and is
// withdrawn.
bool bridge::pair_imsic_file_bypass(hart_id_t hart, const imsic_bypass_bracket& bracket) {
  bool machine = false;
  if (!imsic_file_write_of_hart(hart, bracket.pa, bracket.data, machine))
    return false;
  const uint32_t identity = static_cast<uint32_t>(bracket.data);
  const auto ahead = std::find_if(imsic_msi_ahead_.begin(), imsic_msi_ahead_.end(), [machine, identity](const imsic_msi_ahead_t& msi) {
    return msi.guest_file == 0 && msi.machine == machine && msi.data == identity;
  });
  if (ahead == imsic_msi_ahead_.end())
    return false;
  const bool withdrawn = !imsic_file_bypass_visible_before_ && imsic_file_identity_visible(hart, bracket.cycle, machine, bracket.pa, identity, true);
  ++imsic_file_bypass_msi_ahead_count_;
  bridge_log(cvm::MEDIUM, "<{}> IMSIC bypass: {} file write already delivered by MSI {} cycles, {} retires earlier{} [pa={:#x} data={:#x}]\n", bracket.cycle,
             machine ? "M" : "S", static_cast<int64_t>(bracket.cycle) - static_cast<int64_t>(ahead->cycle), retire_count_ - ahead->retire,
             withdrawn ? ", identity withdrawn" : "", bracket.pa, identity);
  imsic_msi_ahead_.erase(ahead);
  return true;
}

// An identity that the bypass made visible in the Whisper file ahead of the
// DUT is withdrawn when no hold covers it, and the MSI poke sets it pending at
// the point the DUT receives it. An identity visible before the bypass, or
// hidden by its enable bit or the threshold, gains no claimable state from it.
void bridge::track_imsic_file_bypass(hart_id_t hart, const imsic_bypass_bracket& bracket, std::bitset<64> raised) {
  bool machine = false;
  if (!imsic_file_write_of_hart(hart, bracket.pa, bracket.data, machine))
    return;
  const uint32_t identity = static_cast<uint32_t>(bracket.data);
  const bool withheld = raised.none() && !imsic_file_bypass_visible_before_ && imsic_file_identity_visible(hart, bracket.cycle, machine, bracket.pa, identity, true);
  imsic_file_bypass_.push_back({machine, identity, bracket.pa, {bracket.cycle, retire_count_}, withheld, raised});
  ++imsic_file_bypass_tracked_count_;
  if (withheld)
    ++imsic_file_bypass_withheld_count_;
  bridge_log(cvm::MEDIUM, "<{}> IMSIC bypass: {} file identity {:#x} {} until MSI delivery [pa={:#x} in_flight={}]\n", bracket.cycle, machine ? "M" : "S", identity,
             withheld ? "withheld" : "in flight", bracket.pa, imsic_file_bypass_.size());
}

void bridge::release_imsic_file_bypass(hart_id_t hart, const mem_t& m) {
  bool machine = false;
  if (!imsic_file_write_of_hart(hart, m.pa, m.data, machine))
    return;
  const uint32_t identity = static_cast<uint32_t>(m.data);
  const auto entry = std::find_if(imsic_file_bypass_.begin(), imsic_file_bypass_.end(), [machine, identity](const imsic_file_bypass_t& bypass) {
    return bypass.machine == machine && bypass.identity == identity;
  });
  if (entry == imsic_file_bypass_.end()) {
    imsic_msi_ahead_.push_back({0, identity, m.cycle, retire_count_, machine});
    bridge_log(cvm::MEDIUM, "<{}> IMSIC MSI: {} file write with no bypass in flight [data={:#x}]\n", m.cycle, machine ? "M" : "S", identity);
    return;
  }
  ++imsic_file_bypass_msi_release_count_;
  bridge_log(cvm::MEDIUM, "<{}> IMSIC MSI: {} file write delivered after {} cycles, {} retires [data={:#x} withheld={} in_flight={}]\n", m.cycle, machine ? "M" : "S",
             static_cast<int64_t>(m.cycle) - static_cast<int64_t>(entry->origin.cycle), retire_count_ - entry->origin.retire, identity, entry->withheld,
             imsic_file_bypass_.size() - 1);
  imsic_file_bypass_.erase(entry);
}

// A withheld identity whose MSI is not observed within the retire window that
// bounds the other interrupt resynchs is set pending in Whisper, so that a
// write the DUT never delivers is compared from then on.
void bridge::expire_imsic_file_bypass(hart_id_t hart, uint64_t cycle) {
  expire_imsic_msi_ahead();
  for (auto entry = imsic_file_bypass_.begin(); entry != imsic_file_bypass_.end();) {
    if (retire_count_ - entry->origin.retire < FLAGS_mip_resynch_threshold) {
      ++entry;
      continue;
    }
    const imsic_file_bypass_t expired = *entry;
    entry = imsic_file_bypass_.erase(entry);
    ++imsic_file_bypass_expired_count_;
    bridge_log(cvm::MEDIUM, "<{}> IMSIC bypass: {} file write expired without MSI delivery after {} cycles, {} retires [data={:#x} withheld={}]\n", cycle,
               expired.machine ? "M" : "S", static_cast<int64_t>(cycle) - static_cast<int64_t>(expired.origin.cycle), retire_count_ - expired.origin.retire,
               expired.identity, expired.withheld);
    if (expired.withheld) {
      mem_t m;
      m.valid = true;
      m.cycle = cycle;
      m.pa = expired.pa;
      m.data = expired.identity;
      m.size = 4;
      m.intr_during_ucode = false;
      process_imsic_msi(hart, m);
    }
  }
}

static uint32_t topei_identity(uint64_t topei) {
  return static_cast<uint32_t>((topei >> 16) & 0x7ff);
}

// A record describes one difference between the two claim orders. A second
// delivery of either identity, or another claim whose own order is open,
// changes that difference in a way the record does not follow, so the record
// ends there.
void bridge::close_imsic_claim_order(bool machine, uint64_t cycle, const char* reason) {
  const auto order = std::find_if(imsic_claim_order_.begin(), imsic_claim_order_.end(), [machine](const imsic_claim_order_t& o) { return o.machine == machine; });
  if (order == imsic_claim_order_.end())
    return;
  ++imsic_claim_order_closed_count_;
  bridge_log(cvm::MEDIUM, "<{}> IMSIC claim order: {} file record closed, {} [dut_pending={:#x} dut_claimed={:#x}] after {} cycles, {} retires\n", cycle, machine ? "M" : "S", reason,
             order->dut_pending, order->dut_claimed, static_cast<int64_t>(cycle) - static_cast<int64_t>(order->origin.cycle), retire_count_ - order->origin.retire);
  imsic_claim_order_.erase(order);
}

// The topei value ahead of the poke is the one a claim executed before the
// delivery reads. A rejected peek leaves no such value, and the write is then
// recorded as leaving the top identity unchanged.
void bridge::note_imsic_file_msi(hart_id_t hart, const mem_t& m) {
  bool machine = false;
  if (!imsic_file_write_of_hart(hart, m.pa, m.data, machine))
    return;
  const uint32_t identity = static_cast<uint32_t>(m.data);
  const auto order = std::find_if(imsic_claim_order_.begin(), imsic_claim_order_.end(), [machine](const imsic_claim_order_t& o) { return o.machine == machine; });
  if (order != imsic_claim_order_.end() && (order->dut_pending == identity || order->dut_claimed == identity))
    close_imsic_claim_order(machine, m.cycle, "identity delivered again");
  std::erase_if(imsic_claimed_identity_, [machine, identity](const imsic_claimed_identity_t& claimed) { return claimed.machine == machine && claimed.identity == identity; });
  const uint64_t topei_addr = machine ? mtopei.address : stopei.address;
  uint64_t top = 0;
  bool valid = false;
  if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, 'c', topei_addr, top, valid) || !valid)
    top = uint64_t{identity} << 16;
  imsic_file_msi_.push_back({machine, m.pa, identity, topei_identity(top), m.cycle});
}

// The DUT executes a topei claim ahead of its retire, and the retire stream
// does not carry that point. One write delivered to the same file within
// topei_claim_msi_window cycle stamps of the retire can therefore lie on either
// side of the claim in the DUT, while Whisper has it applied ahead of the claim.
// A claim with a destination reports its identity and is replayed on a mismatch;
// one without is recorded here, with the identity Whisper is about to claim.
void bridge::imsic_claim_order_pre_step(hart_id_t hart, const rv_instr_t& d) {
  imsic_topei_step_ = {};
  imsic_claim_order_resolved_ = false;
  uint32_t csr_addr = 0;
  if (patch_mode_ != NO_PATCH || d.trap || d.nmi || !cosim_util::is_csr_opcode(d.opcode, csr_addr))
    return;
  // stopei addresses a guest file in a virtualized mode.
  const bool machine = csr_addr == mtopei.address;
  if (!machine && (csr_addr != stopei.address || d.priv == VS || d.priv == VU))
    return;
  constexpr uint32_t funct3_write_mask = 0x3;
  constexpr uint32_t funct3_csrrw = 0x1;
  const uint32_t funct3 = (d.opcode >> 12) & 0x7;
  const uint32_t rs1 = (d.opcode >> 15) & 0x1f;
  const uint32_t rd = (d.opcode >> 7) & 0x1f;
  const bool write = (funct3 & funct3_write_mask) == funct3_csrrw || rs1 != 0;
  const auto in_file = [machine](const auto& entry) { return entry.machine == machine; };
  const auto msis = std::count_if(imsic_file_msi_.begin(), imsic_file_msi_.end(), in_file);
  bool tracked = std::any_of(imsic_claim_order_.begin(), imsic_claim_order_.end(), in_file);
  if (tracked && write && (rd == 0 || msis != 0)) {
    close_imsic_claim_order(machine, d.cycle, rd == 0 ? "file claimed again before a topei value was reported" : "claim with a destination retired with a write of its own delivered");
    tracked = false;
  }
  bool candidate = false;
  if (!tracked && write && rd == 0 && msis == 1) {
    const auto msi = std::find_if(imsic_file_msi_.begin(), imsic_file_msi_.end(), in_file);
    candidate = d.cycle >= msi->cycle && d.cycle - msi->cycle <= FLAGS_topei_claim_msi_window;
  }
  uint32_t top_before = 0;
  if (candidate) {
    const uint64_t topei_addr = machine ? mtopei.address : stopei.address;
    uint64_t top = 0;
    bool valid = false;
    candidate = cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, 'c', topei_addr, top, valid) && valid;
    top_before = topei_identity(top);
  }
  imsic_topei_step_ = {true, machine, write, candidate, rd, top_before};
}

bool bridge::imsic_topei_step_values(const rv_instr_t& d, uint64_t& dut, uint64_t& iss) const {
  const uint32_t rd = imsic_topei_step_.rd;
  const auto value_of = [rd](const std::vector<gpr_t>& gprs, uint64_t& value) {
    const auto gpr = std::find_if(gprs.begin(), gprs.end(), [rd](const gpr_t& g) { return g.valid && g.rd_addr == rd; });
    if (gpr == gprs.end())
      return false;
    value = gpr->rd_wdata;
    return true;
  };
  return value_of(d.gpr, dut) && value_of(w_.gpr, iss);
}

// The orders differ only when the write made its identity the top one and
// Whisper's claim took it: a claim ahead of the write takes the previous top
// and leaves the new identity pending. A later topei value that matches
// Whisper's, where the other order would have shown dut_pending, proves the
// DUT applied the write first as well.
void bridge::imsic_claim_order_post_step(const rv_instr_t& d, const whisper_state_t& w) {
  const imsic_topei_step_t& access = imsic_topei_step_;
  if (!access.valid || w.trap)
    return;
  const auto in_file = [&access](const auto& entry) { return entry.machine == access.machine; };
  const auto order = std::find_if(imsic_claim_order_.begin(), imsic_claim_order_.end(), in_file);
  if (order == imsic_claim_order_.end()) {
    const auto msi = std::find_if(imsic_file_msi_.begin(), imsic_file_msi_.end(), in_file);
    if (!access.candidate || msi == imsic_file_msi_.end() || msi->top_before == msi->identity || access.top_before != msi->identity)
      return;
    imsic_claim_order_.push_back({access.machine, msi->pa, msi->identity, msi->top_before, {d.cycle, retire_count_}});
    ++imsic_claim_order_armed_count_;
    bridge_log(cvm::MEDIUM, "<{}> IMSIC claim order: {} file claim without a destination took identity {:#x}, delivered {} cycle stamps ahead of its retire; a claim ahead of the delivery takes {:#x}\n", d.cycle,
               access.machine ? "M" : "S", msi->identity, d.cycle - msi->cycle, msi->top_before);
    return;
  }
  uint64_t dut = 0;
  uint64_t iss = 0;
  if (access.rd == 0 || !imsic_topei_step_values(d, dut, iss))
    return;
  const uint32_t iss_identity = topei_identity(iss);
  if (dut == iss && (iss_identity == 0 || order->dut_pending < iss_identity))
    close_imsic_claim_order(access.machine, d.cycle, "the DUT reported the order Whisper applied");
}

// The DUT reports as top the identity that Whisper's recorded claim took: the
// DUT claimed ahead of the delivery. Whisper's file is brought to that order,
// with dut_pending set pending and dut_claimed claimed. A claim with a
// destination is undone first and repeated on the corrected file; when it
// took dut_claimed in Whisper the two files already agree.
bool bridge::imsic_claim_order_resynch(hart_id_t hart, const rv_instr_t& d) {
  const imsic_topei_step_t access = imsic_topei_step_;
  if (!access.valid || access.rd == 0)
    return false;
  const auto order = std::find_if(imsic_claim_order_.begin(), imsic_claim_order_.end(), [&access](const imsic_claim_order_t& o) { return o.machine == access.machine; });
  uint64_t dut = 0;
  uint64_t iss = 0;
  if (order == imsic_claim_order_.end() || !imsic_topei_step_values(d, dut, iss))
    return false;
  const uint32_t iss_identity = topei_identity(iss);
  if (topei_identity(dut) != order->dut_pending || (iss_identity != 0 && iss_identity <= order->dut_pending))
    return false;

  const imsic_claim_order_t resolved = *order;
  imsic_claim_order_.erase(order);
  const uint64_t topei_addr = access.machine ? mtopei.address : stopei.address;
  bool withdrawn = false;
  if (!access.write || iss_identity != resolved.dut_claimed) {
    if (access.write) {
      if (iss_identity != 0)
        poke_mem(hart, d.cycle, resolved.pa, 4, iss_identity, false, false);
      poke_mem(hart, d.cycle, resolved.pa, 4, resolved.dut_pending, false, false);
    } else {
      mem_t m;
      m.valid = true;
      m.cycle = d.cycle;
      m.pa = resolved.pa;
      m.data = resolved.dut_pending;
      m.size = 4;
      m.intr_during_ucode = false;
      process_imsic_msi(hart, m);
    }
    if (resolved.dut_claimed != 0)
      withdrawn = imsic_file_identity_visible(hart, d.cycle, access.machine, resolved.pa, resolved.dut_claimed, true);
    if (access.write) {
      uint64_t top = 0;
      peek_resource(hart, 'c', topei_addr, top);
      if (topei_identity(top) == resolved.dut_pending)
        poke_resource(hart, d.cycle, 'c', topei_addr, top);
    }
  }
  if (resolved.dut_claimed != 0)
    imsic_claimed_identity_.push_back({access.machine, resolved.dut_claimed});
  ++imsic_claim_order_reconciled_count_;
  imsic_claim_order_resolved_ = true;
  bridge_log(cvm::MEDIUM, "<{}> Resynch: Reason=[imsic_claim_order] [{} file dut={:#x} iss={:#x} dut_pending={:#x} dut_claimed={:#x} withdrawn={}] after {} cycles, {} retires\n", d.cycle,
             access.machine ? "M" : "S", dut, iss, resolved.dut_pending, resolved.dut_claimed, withdrawn, static_cast<int64_t>(d.cycle) - static_cast<int64_t>(resolved.origin.cycle),
             retire_count_ - resolved.origin.retire);
  return true;
}

// The DUT holds an identity only through a delivered write or a CSR write
// that Whisper executes as well. A kept identity that the DUT reports as top,
// while Whisper's own value shows the file without it, therefore was not
// claimed by the DUT: the reconciliation's inference is contradicted and the
// mismatch is left to fail the compare.
bool bridge::imsic_claimed_identity_reported(const rv_instr_t& d) {
  const imsic_topei_step_t& access = imsic_topei_step_;
  uint64_t dut = 0;
  uint64_t iss = 0;
  if (!access.valid || access.rd == 0 || imsic_claimed_identity_.empty() || !imsic_topei_step_values(d, dut, iss))
    return false;
  const uint32_t dut_identity = topei_identity(dut);
  const uint32_t iss_identity = topei_identity(iss);
  const bool kept = std::any_of(imsic_claimed_identity_.begin(), imsic_claimed_identity_.end(), [&access, dut_identity](const imsic_claimed_identity_t& claimed) {
    return claimed.machine == access.machine && claimed.identity == dut_identity;
  });
  if (!kept || (iss_identity != 0 && iss_identity <= dut_identity))
    return false;
  ++imsic_claim_order_refused_count_;
  bridge_log(cvm::MEDIUM, "<{}> IMSIC claim order: {} file reports identity {:#x} as top, which a reconciliation took as claimed by the DUT and no write delivered since [dut={:#x} iss={:#x}]\n", d.cycle,
             access.machine ? "M" : "S", dut_identity, dut, iss);
  return true;
}

void bridge::process_imsic_msi(hart_id_t hart, const mem_t& m) {
  bridge_log(cvm::MEDIUM, "<{}> IMSIC write: [addr={:#x} data={:#x}]\n", m.cycle, m.pa, m.data);

  // Store latest IMSIC operation details
  latest_imsic_ = std::make_pair(m.pa, 0);

  // Poke imsic write into whisper memory
  bool seip_prev;
  peek_seip(hart, m.cycle, seip_prev);
  peek_mip(hart, m.cycle, tmp_mip_prev_);
  poke_mem(hart, m.cycle, m.pa, 4, m.data, false, false);

  // Peek mip to check if expected to be taken
  std::bitset<64> w_mip;
  bool w_seip;
  peek_mip(hart, m.cycle, w_mip);
  peek_seip(hart, m.cycle, w_seip);
  check_mip_change(tmp_mip_prev_, w_mip, seip_prev, w_seip, true);
  e_mip_ = (w_mip[MEI] << MEI) | ((w_mip[SEI] | w_seip) << SEI) | (w_mip[VSEI] << VSEI) | (w_mip[SGEI] << SGEI);
  bridge_log(cvm::MEDIUM, "<{}> IMSIC write: mip[MEI]={} mip[SEI]={} seip={}\n", m.cycle, w_mip[MEI], w_mip[SEI], w_seip);

  // Record possible new update in mip_
  mip_ |= e_mip_;
  tmp_mip_prev_ |= (seip_prev << SEI);
  tmp_mip_latest_ = (tmp_mip_prev_ | e_mip_);

  if ((seip_prev != w_seip) || (tmp_mip_prev_.to_ullong() != w_mip.to_ullong()))
    check_and_defer_interrupt(hart, m.cycle, mip_, m.intr_during_ucode);
}

void bridge::check_mip_change(std::bitset<64>& mip_prev, std::bitset<64> mip_new, bool seip_prev, bool seip_new, bool consider_seip) {
  // Track every mip bit that toggled since the last step, not just the net level
  // difference. A bit that de-asserts and re-asserts between two retires is a new
  // assertion that the DUT instruction could not have observed.
  mip_changed_since_last_step_ |= (mip_prev ^ mip_new);

  auto bits_set = mip_new.to_ullong() & ~(mip_prev.to_ullong());
  uint32_t start = 0;
  while (bits_set) {
    if (bits_set & 1)
      whisper_mip_age_[start] = 1;
    start++;
    bits_set >>= 1;
  }
  auto bits_clr = mip_prev.to_ullong() & ~(mip_new.to_ullong());
  start = 0;
  while (bits_clr) {
    if (bits_clr & 1)
      whisper_mip_clr_age_[start] = 1;
    start++;
    bits_clr >>= 1;
  }
  // The SEIP pin is outside the mip register peek, so its toggle is recorded here
  if (consider_seip) {
    if (seip_new != seip_prev)
      mip_changed_since_last_step_.set(SEI);
    if (seip_new == seip_prev) {
      // While a bypass holds SEI, the DUT pin still trails the rise that the
      // bypass made in Whisper, whatever other write this poke delivered. The
      // age of that rise runs on to the release of the hold or to the threshold.
      if (!imsic_bypass_held_mip_.test(SEI))
        whisper_mip_age_.erase(SEI);
      whisper_mip_clr_age_.erase(SEI);
    } else if (seip_new) {
      whisper_mip_age_[SEI] = 1;
      whisper_mip_clr_age_.erase(SEI);
    } else {
      whisper_mip_clr_age_[SEI] = 1;
      whisper_mip_age_.erase(SEI);
    }
  }
}

bool bridge::check_and_defer_interrupt(hart_id_t hart, uint64_t time, std::bitset<64> mip, bool intr_during_ucode) {
  bool w_intr = false, virt_mode = false;
  uint64_t w_cause = 0;
  check_interrupt(hart, time, w_intr, w_cause, virt_mode);

  if (!w_intr)
    return false;

  uint64_t w_defer_mip;
  bool valid;
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, 's', WhisperSpecialResource::DeferredInterrupts, w_defer_mip, valid) || !valid) && FLAGS_whisper_client_check) {
    error("Hart {}: Failed whisper API call - whisperGetDeferredInterrupts\n", hart);
    return false;
  }

  uint64_t defer_cause_mip = uint64_t{1} << w_cause;

  defer_interrupt(hart, time, mip.to_ullong() | defer_cause_mip | w_defer_mip);

  if (intr_during_ucode) {
    intr_during_ucode_ |= (tmp_mip_prev_ ^ tmp_mip_latest_);
    bridge_log(cvm::MEDIUM, "<{}> Interrupt came in during ucode sequence, will defer it a step, undefer it in post-step, defer_mip={:#x}, intr_during_ucode={:#x}\n", time, mip.to_ullong() | defer_cause_mip | w_defer_mip, intr_during_ucode_.to_ullong());
  }
  // Keep track of deferred interrupts locally in bridge
  // Update the deferred_intr_age_ map for the interrupt cause being deferred
  if (deferred_intr_age_.find(w_cause) == deferred_intr_age_.end()) {
    deferred_intr_age_[w_cause] = 0;
  }

  tmp_mip_prev_ = tmp_mip_latest_;
  return true;
}

void bridge::defer_interrupt(hart_id_t hart, uint64_t cycle, uint64_t mip) {
  // Applied here rather than at each caller: several callers replace the whole
  // mask, including the post-step reset after a partial deferral.
  mip |= imsic_bypass_held_mip_.to_ullong();
  bridge_log(cvm::MEDIUM, "<{}> Defer interrupt: mip={:#x}\n", cycle, mip);

  bool valid;
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, cycle, 's', WhisperSpecialResource::DeferredInterrupts, mip, false, false, valid) || !valid) && FLAGS_whisper_client_check) {
    error("Hart {}: Failed to poke DeferredInterrupts\n", hart);
    return;
  }

  deferred_intr_ = (mip != 0) ? true : false;
}

void bridge::defer_nmi(hart_id_t hart, uint64_t cycle, uint64_t nmip) {
  bridge_log(cvm::MEDIUM, "<{}> Defer nmi: NMIs={:#x}\n", cycle, nmip);
  bool valid;
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, cycle, 's', WhisperSpecialResource::DeferredNmis, nmip, false, false, valid) || !valid) && FLAGS_whisper_client_check) {
    error("Hart {}: Failed to poke DeferredNmis\n", hart);
    return;
  }
}

void bridge::peek_deferred_interrupts(hart_id_t hart, uint64_t& w_defer_mip) {
  bool valid;
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, 's', WhisperSpecialResource::DeferredInterrupts, w_defer_mip, valid) || !valid) && FLAGS_whisper_client_check) {
    error("Hart {}: Failed to poke DeferredInterrupts\n", hart);
    return;
  }
  bridge_log(cvm::MEDIUM, "<{}> Whisper peek: deferred_interrupts: {:#x}\n", hart, w_defer_mip);
}

void bridge::check_interrupt(hart_id_t hart, uint64_t cycle, bool& taken, uint64_t& cause, bool& virt_mode) {
  if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperCheckInterruptRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, taken, cause, virt_mode)) {
    error("Hart {}: Failed whisper API call - whisperCheckInterrupt\n", hart);
    // Avoid callers consuming uninitialized outputs.
    taken = false;
    cause = 0;
    virt_mode = false;
    return;
  }

  // With AIA the reply carries the vstopi identity, the S-level code of a VS-level
  // interrupt, while the deferral bookkeeping is mip-ordered.
  cause = intr_mip_bit(cause, virt_mode);

  bridge_log(cvm::MEDIUM, "<{}> Whisper check_interrupt: taken={} cause={} next_virt_mode?{}\n", cycle, taken, intr_name(cause), virt_mode);
}

void bridge::poke_nmi(hart_id_t hart, uint64_t time, uint64_t cause) {
  nmi_age_[cause] = 0; // Age
  nmip_[cause] = 1;
  bridge_log(cvm::MEDIUM, "<{}> Whisper poke: nmi: {:#x}\n", time, cause);

  if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperNmiRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, time, cause)) {
    error("Hart {}: Failed to poke nmi\n", hart);
    return;
  }
}

void bridge::clear_nmi(hart_id_t hart, uint64_t time, uint64_t cause) {
  // clears a specific NMI cause
  bridge_log(cvm::MEDIUM, "<{}> Whisper clear nmi cause:{}\n", time, cause);
  nmip_[cause] = 0;
  nmi_age_.erase(cause);
  if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperClearNmiCauseRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, time, cause)) {
    error("Hart {}: Failed to clear nmi cause {}\n", hart, cause);
    return;
  }
}
void bridge::clear_nmi(hart_id_t hart, uint64_t time) {
  // clears all NMI
  bridge_log(cvm::MEDIUM, "<{}> Whisper clear nmi\n", time);

  if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperClearNmiRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, time)) {
    error("Hart {}: Failed to clear nmi\n", hart);
    return;
  }
}

void bridge::poke_mip(hart_id_t hart, uint64_t time, std::bitset<64> mip_val) {
  bridge_log(cvm::MEDIUM, "<{}> Whisper poke: mip={:#x} mvip={:#x}\n", time, mip_val.to_ullong(), mvip_);

  bool valid;
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, time, 'c', mip.address, mip_val.to_ullong(), false, false, valid)) && FLAGS_whisper_client_check) {
    error("Hart {}: Failed to poke mip csr\n", hart);
    return;
  }
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, time, 'c', mvip.address, mvip_, false, false, valid)) && FLAGS_whisper_client_check) {
    error("Hart {}: Failed to poke mvip csr\n", hart);
    return;
  }
}

void bridge::peek_mip(hart_id_t hart, uint64_t time, std::bitset<64>& mip_val) {
  bool valid;
  uint64_t w_mip;
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, 'c', mip.address, w_mip, valid)) && FLAGS_whisper_client_check) {
    error("Hart {}: Failed to peek mip\n", hart);
    return;
  }
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, 'c', mvip.address, mvip_, valid)) && FLAGS_whisper_client_check) {
    error("Hart {}: Failed to peek mvip\n", hart);
    return;
  }

  bridge_log(cvm::MEDIUM, "<{}> Whisper peek: mip: {:#x}\n", time, w_mip);
  mip_val = std::bitset<64>(w_mip);
}

void bridge::peek_seip(hart_id_t hart, uint64_t time, bool& seip) {
  uint64_t w_seip;
  if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperGetSeiPinRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, w_seip)) {
    error("Hart {}: Failed to peek seip\n", hart);
    return;
  }

  bridge_log(cvm::MEDIUM, "<{}> Whisper peek: seip: {}\n", time, w_seip);
  seip = w_seip ? true : false;
}

void bridge::process_debug_haltreq(bool haltreq) {
  debug_haltreq_asserted = haltreq;
}

// Debug Mode
void bridge::enter_debug_mode(rv_debug_t& d) {
  // Default debug rom from riscv-dbg open source: https://github.com/pulp-platform/riscv-dbg/blob/master/debug_rom/debug_rom.S
  uint64_t debugROM[26] = {
      0x7b2000737b202473,
      0x7b30257310852823,
      0xf1402473a41ff06f,
      0x7b2024737b302573,
      0x10052423f9dff06f,
      0x7b04307304046413,
      0x000474337b042073,
      0x1804641300047433,
      0x001000737b202473,
      0x7b30257310052c23,
      0x00c5151300c55513,
      0x00000517fd5ff06f,
      0xf8041ee300247413,
      0x4004440300a40433,
      0xf140247304041a63,
      0x0014741340044403,
      0x00a4043310852023,
      0xf140247304041863,
      0x0044741340044403,
      0x00a40433f1402473,
      0x00c5151300c55513,
      0x000005177b351073,
      0x7b2410730ff0000f,
      0x000000130640006f,
      0x000000130b40006f,
      0x000000130180006f};
  bridge_log(cvm::NONE, "<{}> Enter debug mode\n", d.cycle);
  if (!debug_mode_ && d.enter) {
    if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperEnterDebugRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), d.hart)) {
      error("Hart {}: Failed to enter debug mode\n", id_);
      return;
    }
  }

  debug_mode_ = true;

  uint32_t cluster_id = 0;
  // Legacy flow: poke hardcoded ROM into Whisper memory at debug_entry_pc.
  // New flow (+debugrom): real ROM already loaded via sysmod/whisper_client; skip poke.
  if (!FLAGS_debugrom) {
    for (int i = 25; i >= 0; i--) {
      uint64_t debugROM_loc = generate_dm_device_addr(cluster_id) + FLAGS_debug_entry_pc_offset + (25 - i) * 8;
      poke_mem(d.hart, 0, debugROM_loc, 8, debugROM[i], false, false);
    }
  }
}

void bridge::exit_debug_mode(rv_debug_t& d) {
  bridge_log(cvm::NONE, "<{}> Exit debug mode\n", d.cycle);
  defer_interrupt(d.hart, d.cycle, 0);
  defer_nmi(d.hart, d.cycle, 0);
  debug_mode_ = false;
}

uint64_t bridge::modify_csr_data(hart_id_t hart, uint64_t addr, uint64_t data, uint8_t priv) {
  uint64_t result = data;
  if (addr >= pmpaddr0.address && addr <= pmpaddr15.address) {
    bool valid;
    uint64_t pmpcfg, mask, reset, read_mask;
    uint64_t i, pmp_cfg_reg, pmp_cfg_index;
    // For PMP addresses, which bits of the pmpcfgs to look for
    i = addr - pmpaddr0.address;
    pmp_cfg_reg = ((i * 8) / 64) * 2;
    pmp_cfg_index = (i * 8) % 64;
    if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekCsrRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, pmpcfg0.address + pmp_cfg_reg, pmpcfg, mask, reset, read_mask, valid)) && FLAGS_whisper_client_check) {
      error("Hart {}: Failed to peek CSR : {:#x} in modify_csr_data()\n", hart, (pmpaddr0.address + pmp_cfg_reg));
    };
    if ((pmpcfg >> (pmp_cfg_index + 4)) & 0x1) {
      result = data | 0x1ff;
    } else {
      result = data & 0xfffffffffffffc00;
    }
  }
  for (size_t i = 0; i < 4; i++) {
    if ((addr == hstateen0.address + i) || (addr == sstateen0.address + i)) {
      bool valid;
      uint64_t mstateen, mask_iss, reset, read_mask;
      if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekCsrRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, mstateen0.address + i, mstateen, mask_iss, reset, read_mask, valid)) && FLAGS_whisper_client_check) {
        error("Hart {}: Failed to peek CSR : {:#x}\n", hart, mstateen0.address + i);
      }
      result &= mstateen;
      if ((addr == sstateen0.address + i) && priv == VS) {
        bool valid;
        uint64_t hstateen, mask_iss, reset, read_mask;
        if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekCsrRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, hstateen0.address + i, hstateen, mask_iss, reset, read_mask, valid)) && FLAGS_whisper_client_check) {
          error("Hart {}: Failed to peek CSR : {:#x}\n", hart, hstateen0.address + i);
        }
        result &= hstateen;
      }
      break;
    }
  }
  return result;
}

uint64_t bridge::modify_csr_mask(hart_id_t hart, uint64_t addr, uint64_t data, uint64_t mask) {
  uint64_t result = mask;
  if (addr == vl.address)
    result = mask;
  else if ((hypervisor_csr_map_.find(addr) != hypervisor_csr_map_.end()) && (!hyp_enabled())) {
    // Do not peek Hypervisor CSRs when MISA.H = 0
  } else
    result = mask & get_csr_mask(hart, addr);
  if (addr >= pmpaddr0.address && addr <= pmpaddr15.address) {
    bool valid;
    uint64_t pmpcfg, mask_iss, reset, read_mask;
    uint64_t i, pmp_cfg_reg, pmp_cfg_index;
    // For PMP addresses, which bits of the pmpcfgs to look for
    i = addr - pmpaddr0.address;
    pmp_cfg_reg = ((i * 8) / 64) * 2;
    pmp_cfg_index = (i * 8) % 64;
    if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekCsrRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, pmpaddr0.address + pmp_cfg_reg, pmpcfg, mask_iss, reset, read_mask, valid)) && FLAGS_whisper_client_check) {
      error("Hart {}: Failed to peek CSR : {:#x} in modify_csr_mask()\n", hart, (pmpaddr0.address + pmp_cfg_reg));
    }
    if ((pmpcfg >> (pmp_cfg_index + 4)) & 0x1) {
      result = result | 0x1ff;
    } else {
      result = result | 0x3ff;
    }
  }
  if (addr == hgatp.address) {
    uint64_t dut_hgatp = get_csr(id_, src_t::dut, hgatp.address);
    uint64_t new_hgatp = (data & result) | (dut_hgatp & ~result);
    uint64_t mode = new_hgatp >> 60;
    const bool valid_mode = std::find(hgatp_valid_modes.begin(), hgatp_valid_modes.end(), mode) != hgatp_valid_modes.end();
    if (!valid_mode) {
      result = result & 0xfffffffffffffffULL;
    }
  }

  // Handle PMM legal values during write, valid PMM values are 2'b00 and 2'b10, rvde-19017
  if ((addr == mseccfg.address) || (addr == menvcfg.address) || (addr == henvcfg.address) || (addr == senvcfg.address) || (addr == hstatus.address)) {
    bool pmm_legal = false;
    if (addr == hstatus.address) {
      uint16_t pmm = (((data & result) >> pmm_hstatus_mask_lo) & ((1 << pmm_mask_size) - 1));
      for (uint16_t pmm_legal_value : pmm_legal_values) {
        if (pmm == pmm_legal_value) {
          pmm_legal = true;
          break;
        }
      }
      if (!pmm_legal) {
        uint64_t bitmask = ((1ULL << pmm_mask_size) - 1) << pmm_hstatus_mask_lo; // Create a mask for bits to clear
        result = result & ~bitmask;
      }
    } else {
      uint16_t pmm = (((data & result) >> pmm_cfgs_mask_lo) & ((1 << pmm_mask_size) - 1));
      for (uint16_t pmm_legal_value : pmm_legal_values) {
        if (pmm == pmm_legal_value) {
          pmm_legal = true;
          break;
        }
      }
      if (!pmm_legal) {
        uint64_t bitmask = ((1ULL << pmm_mask_size) - 1) << pmm_cfgs_mask_lo; // Create a mask for bits to clear
        result = result & ~bitmask;
      }
    }
  }

  // Handle PMM legal values during write, valid PMM values are 2'b00 and 2'b10
  if ((addr == mseccfg.address) || (addr == menvcfg.address) || (addr == henvcfg.address) || (addr == senvcfg.address) || (addr == hstatus.address)) {
    if (addr == hstatus.address) {
      uint16_t pmm = (((data & result) >> 48) & 0x3);
      if (!(pmm == 0 || pmm == 2)) {
        result = result & 0xfffcffffffffffffULL;
      }
    } else {
      uint16_t pmm = (((data & result) >> 32) & 0x3);
      if (!(pmm == 0 || pmm == 2)) {
        result = result & 0xfffffffcffffffffULL;
      }
    }
  }

  // handle mstatus.MPP (upon illegal value, leave it unchanged)
  if ((addr == mstatus.address) || (addr == mnstatus.address)) {
    uint64_t cur = get_csr(hart, src_t::dut, addr);
    uint64_t next = (cur & ~result) | (data & result);
    uint64_t mpp = (next & mstatus_mpp_mask) >> mstatus_mpp_pos;
    if (std::find(mstatus_mpp_legal_values.begin(), mstatus_mpp_legal_values.end(), mpp) == mstatus_mpp_legal_values.end())
      result &= ~mstatus_mpp_mask;
  }

  if (addr == srmcfg.address) {
    uint64_t eff_data = data & mask;
    result = 0xfff0fff;
    if (!(((eff_data & result) & 0xFFF) <= 0xF) || (((eff_data & result) & 0xFFF0000) != 0x0)) {
      result = 0x0;
    } else
      result = result & get_csr_mask(hart, addr); // Similar to HGATP handling
  }
  return result;
}

bool bridge::is_custom_csr(uint64_t addr) {
  return ((addr >= 0x5C0 && addr <= 0x5FF) ||
          (addr >= 0x6C0 && addr <= 0x6FF) ||
          (addr >= 0x7C0 && addr <= 0x7FF) ||
          (addr >= 0x800 && addr <= 0x8FF) ||
          (addr >= 0x9C0 && addr <= 0x9FF) ||
          (addr >= 0xAC0 && addr <= 0xAFF) ||
          (addr >= 0xBC0 && addr <= 0xBFF) ||
          (addr >= 0xCC0 && addr <= 0xCFF) ||
          (addr >= 0xDC0 && addr <= 0xDFF) ||
          (addr >= 0xEC0 && addr <= 0xEFF) ||
          (addr >= 0xFC0 && addr <= 0xFFF));
}

bool bridge::is_csr_allowlist(uint64_t addr) {
  return (addr >= 0xBCA && addr <= 0xBCD);
}

bool bridge::is_csr_allowlist(const std::string& csr_name) {
  return (csr_name.find("c_misa") != std::string::npos);
}

bool bridge::in_resynch_csr_defaults(const std::string& csr_name) const {
  for (const auto& token_csr : cosim_resynch_csr_defaults) {
    if (csr_name.find(token_csr) != std::string::npos)
      return true;
  }
  return false;
}

bool bridge::is_mtimecmp_mmr(uint64_t addr) {
  return (addr == (mtimecmp_mmr() + (id_ * 8)));
}

bool bridge::is_mtime_mmr(uint64_t addr) {
  return (addr == mtime_mmr());
}

void bridge::update_csr(hart_id_t hart, src_t src, uint64_t addr, uint64_t data, cac::optional_const_ref<uint64_t> mask_ref, bool shadow_csr, bool check_en) {

  bool check = false;
  if (auto* csr = CSR::find_csr_by_address(static_cast<std::uint16_t>(addr)); csr && csr->cac_check)
    check = check_en && !in_resynch_csr_defaults(csr->name);

  resource_id_t csr_resource = resource_id_t{
      .resource = resource_t::csr_reg,
      .offset = addr};
  cac::mask_t mask = cac::CreateBitVec<uint64_t>(std::numeric_limits<uint64_t>::max());
  if (mask_ref != std::nullopt) {
    mask = cac::CreateBitVec<uint64_t>(mask_ref.value());
  }
  if (!csr_cac_.SetResource(hart, src, csr_resource, std::move(cac::CreateBitVec<uint64_t>({data})), mask, check)) {
    error("Hart {}: CAC: Failed to SetResource {}\n", hart, csr_resource.ToString());
  }

  // Also update shadow csr if applicable ex: mstatus/sstatus
  if (!shadow_csr) {
    if (auto* csr = CSR::find_csr_by_address(static_cast<std::uint16_t>(addr)); csr && csr->alias_of) {
      uint64_t alias_addr = csr->alias_of->address;
      uint64_t alias_mask;
      if (src == src_t::dut) {
        if (mask_ref)
          alias_mask = mask_ref.value() & get_csr_poke_mask(hart, alias_addr);
        else
          alias_mask = get_csr_poke_mask(hart, alias_addr);
      } else {
        uint64_t mask, poke_mask, read_mask;
        bool valid;
        if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekCsrRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, alias_addr, data, mask, poke_mask, read_mask, valid)) && FLAGS_whisper_client_check) {
          error("Hart {}: Failed to peek csr : {:#x} in update_csr()\n", hart, alias_addr);
        }
        alias_mask = get_csr_poke_mask(hart, alias_addr);
      }
      update_csr(hart, src, alias_addr, data, alias_mask, true);
    }
  }
}

uint64_t bridge::get_csr(hart_id_t hart, src_t src, uint64_t addr) {

  // Special handling for mip
  if ((addr == mip.address || addr == mvip.address) && (src == src_t::iss)) {
    std::bitset<64> mip;
    peek_mip(hart, uint64_t(0), mip);
    if (addr == mvip.address)
      return mvip_;
    return mip.to_ullong();
  }

  std::vector<bool> bool_vec;
  std::vector<uint64_t> dword_vec;
  resource_id_t csr_resource = resource_id_t{
      .resource = resource_t::csr_reg,
      .offset = addr};
  assert(csr_cac_.GetResource(hart, src, csr_resource, bool_vec));
  dword_vec = cac::CreateSizedVec<uint64_t>(bool_vec);
  return dword_vec[0];
}

uint64_t bridge::get_csr_mask(hart_id_t hart, uint64_t addr) {
  bool valid;
  uint64_t data, mask, poke_mask, read_mask;
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekCsrRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, addr, data, mask, poke_mask, read_mask, valid)) && FLAGS_whisper_client_check) {
    error("Hart {}: Failed to peek csr : {:#x} in get_csr()\n", hart, addr);
  }
  if (debug_mode_ && addr == dcsr.address)
    return poke_mask;
  return mask & read_mask;
}

uint64_t bridge::get_csr_poke_mask(hart_id_t hart, uint64_t addr) {
  bool valid;
  uint64_t data, mask, poke_mask, read_mask;
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekCsrRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, addr, data, mask, poke_mask, read_mask, valid)) && FLAGS_whisper_client_check) {
    error("Hart {}: Failed to peek csr : {:#x} in get_csr_poke_mask()\n", hart, addr);
  }
  return poke_mask;
}

void bridge::peek_resource(hart_id_t hart, char resource, uint64_t addr, uint64_t& data) {
  bool valid;
  bool check_condition;
  if (resource == 'c') {
    // For resource 'c', only check the RPC call result, not the valid flag
    check_condition = !cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, resource, addr, data, valid);
  } else {
    // For other resources, check both RPC call result and valid flag
    check_condition = (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, resource, addr, data, valid) || !valid);
  }

  if (check_condition && FLAGS_whisper_client_check) {
    error("Hart {}: Failed to peek resource {} [addr={:#x} data={:#x}]\n", id_, resource, addr, data);
    return;
  }
}

void bridge::poke_resource(hart_id_t hart, uint64_t cycle, char resource, uint64_t addr, uint64_t data) {
  bool valid;
  bool check_condition;
  if (resource == 'c') {
    // For resource 'c', only check the RPC call result, not the valid flag
    check_condition = !cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, cycle, resource, addr, data, false, false, valid);
  } else {
    // For other resources, check both RPC call result and valid flag
    check_condition = (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, cycle, resource, addr, data, false, false, valid) || !valid);
  }

  if (check_condition && FLAGS_whisper_client_check) {
    error("Hart {}: Failed to poke resource {} [addr={:#x} data={:#x}]\n", id_, resource, addr, data);
    return;
  }
}

void bridge::poke_mem(hart_id_t hart, uint64_t cycle, uint64_t addr, unsigned size, uint64_t data, bool cache, bool skipmem) {
  bool valid;
  if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPokeMemRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), hart, cycle, 'm', addr, size, data, cache, skipmem, valid) || !valid) && FLAGS_whisper_client_check) {
    error("Hart {}: Failed to poke memory [addr={:#x} data={:#x}]\n", id_, addr, data);
    return;
  }
}

std::string bridge::get_csr_name(const std::string& csr_addr) {
  unsigned int addr;
  try {
    addr = std::stoul(csr_addr, nullptr, 16);
  } catch (...) {
    return csr_addr;
  }
  auto* csr = find_csr_by_address(addr);
  return csr != nullptr ? csr->name : csr_addr;
}

void bridge::final_phase() {
  // report_metrics();
}

void bridge::process(const rv_tester::terminate_called_mem_checks&) {
  if (terminated_)
    return;
  terminated_ = true;
  if (FLAGS_mcm) {
    end_mcm_ = true;
    bool valid;
    if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmEndRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), id_, pw_.time, valid) || !valid) {
      error("Hart {}: Failed to disable MCM\n", id_);
    }
  }
}

void bridge::report_metrics() {
  if (metrics_reported_)
    return;
  metrics_reported_ = true;
  // A test can end between the Comp and the MSI, so a residual hold is reported
  // without an error.
  print(cvm::MEDIUM, "IMSIC bypass summary: brackets={} holds_armed={} released_by_msi={} released_by_take={} residual_held={:#x}\n",
        imsic_bypass_bracket_count_, imsic_bypass_hold_armed_count_, imsic_bypass_hold_msi_release_count_,
        imsic_bypass_hold_taken_release_count_, imsic_bypass_held_mip_.to_ullong());
  print(cvm::MEDIUM, "IMSIC guest-file bypass summary: armed={} released_by_msi={} expired={} resynchs={} msi_ahead={}\n", imsic_guest_bypass_armed_count_,
        imsic_guest_bypass_msi_release_count_, imsic_guest_bypass_expired_count_, imsic_guest_bypass_resynch_count_, imsic_guest_bypass_msi_ahead_count_);
  print(cvm::MEDIUM, "IMSIC M/S-file bypass summary: tracked={} withheld={} released_by_msi={} expired={} msi_ahead={} residual_in_flight={}\n",
        imsic_file_bypass_tracked_count_, imsic_file_bypass_withheld_count_, imsic_file_bypass_msi_release_count_, imsic_file_bypass_expired_count_,
        imsic_file_bypass_msi_ahead_count_, imsic_file_bypass_.size());
  print(cvm::MEDIUM, "IMSIC claim order summary: armed={} reconciled={} closed={} refused={} open={}\n", imsic_claim_order_armed_count_, imsic_claim_order_reconciled_count_,
        imsic_claim_order_closed_count_, imsic_claim_order_refused_count_, imsic_claim_order_.size());
  for (size_t cause = 0; cause < imsic_bypass_held_mip_.size(); ++cause) {
    if (imsic_bypass_held_mip_.test(cause))
      print(cvm::MEDIUM, "IMSIC bypass residual hold: {} armed at cycle {}, {} retires before termination\n", intr_name(cause),
            imsic_bypass_hold_origin_[cause].cycle, retire_count_ - imsic_bypass_hold_origin_[cause].retire);
  }
  if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperConnectedRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0)))
    return;

  // Need to end mcm before manipulating whisper state for metrics
  whisper_state_t w;
  if (FLAGS_mcm) {
    if (!end_mcm_) {
      bool valid;
      if (!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperMcmEndRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), id_, pw_.time, valid) || !valid) {
        error("Hart {}: Failed to disable MCM\n", id_);
      }
    }
    w = {.tag = pw_.tag + 1, .time = pw_.time + 1};
  } else {
    w = {.tag = step_ + 1, .time = pw_.time + 1};
  }

  if (!FLAGS_metrics)
    return;

  print(cvm::NONE, "[COSIM] Report metrics...\n");
  const auto& prev_whisp_state = pw_;
  const auto& prev_prev_whisp_state = ppw_;
  const int instructions = cac_.GetStep(id_);
  const auto& cpu_cycles = prev_whisp_state.time;
  const double ipc = cpu_cycles ? static_cast<double>(instructions) / static_cast<double>(cpu_cycles) : 0.0;
  const auto& instr = prev_whisp_state.disasm;
  const auto& mode = prev_whisp_state.priv_mode;
  const auto& trap = prev_whisp_state.trap;
  const auto& cmode = (prev_dut_trap_cause_ == 55) && (prev_vec_cmode_first_tag_ == prev_whisp_state.tag + 1); // FIXME: cmode state should be handled in riscv_cluster
  const auto& num_dest = prev_whisp_state.change_count;
  bool rfcm = (prev_whisp_state.resource == 'r' || prev_whisp_state.resource == 'f' || prev_whisp_state.resource == 'c' || prev_whisp_state.resource == 'm');
  const std::string dest = (rfcm ? std::string(1, static_cast<char>(prev_whisp_state.resource)) : "none");
  const std::string dest_addr = (rfcm ? fmt::format("0x{:x}", prev_whisp_state.address) : "none");
  const std::string dest_data = (rfcm ? fmt::format("0x{:x}", prev_whisp_state.value) : "none");
  const auto& src_addr = pd_.mem_read.valid ? pd_.mem_read.pa : 0;
  const auto& prev_instr = prev_prev_whisp_state.disasm;
  const auto& prev_mode = prev_prev_whisp_state.priv_mode;
  const auto& prev_trap = prev_prev_whisp_state.trap;
  const auto& prev_num_dest = prev_prev_whisp_state.change_count;
  const auto test_time = duration_cast<std::chrono::milliseconds>(end_time_ - start_of_test_).count();

  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_num_instructions\": {}}}\n", id_, instructions);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_num_cycles\": {}}}\n", id_, cpu_cycles);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_rvfi_calls\": {}}}\n", id_, rvfi_calls_);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_exec_time_ms\": {}}}\n", id_, test_time);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_whisper_time_ms\": {}}}\n", id_, whisper_time_ / 1000);
  if (test_time != 0) {
    print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_inst_per_sec\": {}}}\n", id_, instructions * 1000 / test_time);
    print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_clks_per_sec\": {}}}\n", id_, cpu_cycles * 1000 / test_time);
  }
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_ipc\": {:.2f}}}\n", id_, ipc);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_instr\": \"{}\"}}\n", id_, instr);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_mode\": {}}}\n", id_, mode);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_trap\": {}}}\n", id_, trap);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_cmode\": {}}}\n", id_, cmode);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_num_dest\": {}}}\n", id_, num_dest);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_dest\": \"{}\"}}\n", id_, dest);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_dest_addr\": \"{}\"}}\n", id_, dest_addr);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_src_addr\": \"{:#x}\"}}\n", id_, src_addr);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_dest_data\": \"{}\"}}\n", id_, dest_data);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_prev_instr\": \"{}\"}}\n", id_, prev_instr);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_prev_mode\": {}}}\n", id_, prev_mode);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_prev_trap\": {}}}\n", id_, prev_trap);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_prev_num_dest\": {}}}\n", id_, prev_num_dest);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_scratchpad_accesses\": {}}}\n", id_, num_sp_accesses_);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_trigger_breakpoint\": {}}}\n", id_, num_trig_breakpoint_);
  for (const auto& width : amocas_widths_) {
    print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_amocas_{}_pass\": {}}}\n", id_, width, num_amocas_pass_[width]);
    print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_amocas_{}_fail\": {}}}\n", id_, width, num_amocas_fail_[width]);
  }
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_vec_instrs\": {}}}\n", id_, num_vector_);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_vec_instrs_excp\": {}}}\n", id_, num_vector_excp_);
  for (const auto& [vtype_name, count] : num_vector_by_vtype_)
    print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_vec_instrs_{}\": {}}}\n", id_, vtype_name, count);

  // Whisper csr values
  const bool dump_csr_metrics = FLAGS_csr_metrics || mismatch_res_ != "";
  bool valid;

  if (dump_csr_metrics) {
    for (const auto* csr : csr_map) {
      uint64_t csr_data;
      if ((!hyp_enabled()) && (hypervisor_csr_map_.find(csr->address) != hypervisor_csr_map_.end())) {
      } else if ((MayPeekCSR_map_.find(csr->address) != MayPeekCSR_map_.end()) && may_peek_csr(csr_data, csr->address)) {
      } else {
        if ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), id_, 'c', csr->address, csr_data, valid)) && FLAGS_whisper_client_check) {
          error("Hart {}: Failed to peek CSR values : {:#x} in report_metrics()\n", id_, csr->address);
        }
        print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_iss_csr_{}\": \"0x{:x}\"}}\n", id_, csr->name, csr_data);
      }
    }
  }
  if (mismatch_res_ != "") {
    print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_mismatch_resource\": \"{}\"}}\n", id_, mismatch_res_);
    print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_mismatch_dut_val\": \"{}\"}}\n", id_, mismatch_dut_);
    print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_mismatch_iss_val\": \"{}\"}}\n", id_, mismatch_iss_);
  }
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_latest_imsic_pa\": \"0x{:x}\"}}\n", id_, latest_imsic_.first);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_latest_imsic_age\": \"{}\"}}\n", id_, latest_imsic_.first == 0 ? 0 : latest_imsic_.second);

  // DUT csr values
  if (dump_csr_metrics) {
    for (const auto* csr : csr_map) {
      uint64_t csr_data = get_csr(id_, src_t::dut, csr->address);
      print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_dut_csr_{}\": \"0x{:x}\"}}\n", id_, csr->name, csr_data);
    }
  }

  // Exceptions and interrupts
  auto print_excp_metric = [&](excp e, std::string_view es) {
    std::string es_lower = std::string(es);
    std::transform(es_lower.begin(), es_lower.end(), es_lower.begin(), [](unsigned char c) { return std::tolower(c); });
    print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_num_exceptions_{}\": {}}}\n", id_, es_lower, num_exceptions_[e]);
  };
  for (const auto& [e, es] : excp_to_string) {
    // The ecall counts are not reported: every test uses ecall for privilege switches
    if (e == ECALL_U || e == ECALL_S || e == ECALL_M)
      continue;
    print_excp_metric(e, es);
  }
  for (const auto& [e, es] : custom_excp_to_string) {
    // The custom vector exception counts are not reported
    if (e == CUSTOM_VLZERO_EXCP || e == CUSTOM_VEC_CMODE || e == CUSTOM_MC2_VEC_CMODE)
      continue;
    print_excp_metric(static_cast<excp>(e), es);
  }
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_num_exceptions_insn_err_access_fault\": {}}}\n", id_, num_exceptions_insn_err_access_fault_);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_num_exceptions_ld_err_access_fault\": {}}}\n", id_, num_exceptions_ld_err_access_fault_);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_num_exceptions_late_st_err_access_fault\": {}}}\n", id_, num_exceptions_late_st_err_access_fault_);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_num_exceptions_insn_hwerr_fault\": {}}}\n", id_, num_exceptions_insn_hwerr_fault_);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_num_exceptions_ld_hwerr_fault\": {}}}\n", id_, num_exceptions_ld_hwerr_fault_);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_num_exceptions_late_st_hwerr_fault\": {}}}\n", id_, num_exceptions_late_st_hwerr_fault_);

  auto print_intr_metric = [&](intr ii, std::string_view is) {
    if (num_taken_interrupts_[ii] != 0) {
      std::string is_lower = std::string(is);
      std::transform(is_lower.begin(), is_lower.end(), is_lower.begin(), [](unsigned char c) { return std::tolower(c); });
      print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_num_taken_interrupts_{}\": {}}}\n", id_, is_lower, num_taken_interrupts_[ii]);
    }
  };
  for (const auto& [i, is] : intr_to_string)
    print_intr_metric(i, is);
  for (const auto& [i, is] : custom_intr_to_string)
    print_intr_metric(static_cast<intr>(i), is);

  // Step one final time to collect metrics for next instruction
  step(id_, w);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_next_instr\": \"{}\"}}\n", id_, w.disasm);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_next_mode\": {}}}\n", id_, w.priv_mode);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_next_trap\": {}}}\n", id_, w.trap);
  print(cvm::NONE, "INFO_PASS_METRIC:{{\"hart{}_next_num_dest\": {}}}\n", id_, w.change_count);
  // Regression level metrics from hart 0
  if (id_ == 0)
    print(cvm::NONE, "INFO_PASS_REGR_METRIC:{{\"name\": \"ipc\", \"value\": {:.2f}, \"type\": \"d\", \"action\": \"avg\"}}\n", ipc); // Average ipc
}

bool bridge::may_peek_csr(uint64_t& data, uint64_t addr) {
  bool valid;
  return ((!cvm::registry::messenger.call<whisperClient<uint64_t>::whisperPeekRPC>(cvm::topology::get_from_hierarchy("TOP.PLATFORM.WHISPER_CLIENT", 0), id_, 'c', addr, data, valid) || !valid) && FLAGS_whisper_client_check);
}
