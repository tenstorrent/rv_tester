// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

#include "whisper_client.h"
#include "cosim/utils/util.h"
#include "whisper_decoder.h"
#include "cvm/plusargs.hpp"
#include "cvm/random.hpp"
#include <map>
#include <sstream>
#include <vector>
#include "cvm/plusargs.hpp"
#include "sysmod_plusargs.h"
//include this file only in whisper_client.cpp
DEFINE_uint32(iss_select_num_rand, 0, "Number of Random addresses"); // "num_rand" and other "num_rand_XX" should be mutually exclusive
DEFINE_uint32(iss_select_num_randpc, 0, "Number of Random PCs");
DEFINE_uint32(iss_select_num_randload, 0, "Number of Random Load addresses");
DEFINE_uint32(iss_select_num_randstore, 0, "Number of Random store addresses");
DEFINE_uint32(iss_select_test_stage_pct, 50, "Percentage of test run, after which we select randoms");
DEFINE_uint32(iss_select_test_range, 200, "Number of steps to get data from");
DEFINE_string(iss_select_bias_instr, "", "these instruction/opcodes will be picked with higher probability");
DEFINE_string(iss_select_ignore, "", "types such as trap/pte will not be picked");
DEFINE_string(iss_select_priv_mode, "", "(comma separated)select only from these privilege modes: M/S/U/VS/VU (no HS)");
DEFINE_string(iss_select_exclude, "",
              "(comma separated) lo:hi address ranges, hi exclusive, never picked. Ranges are also read from "
              "__tb_select_exclude_<name>_start/_end symbol pairs in the +load ELF");

static constexpr const char* kIssSelectExcludePrefix = "__tb_select_exclude_";

// A step is excluded when either its VA or PA falls in a range: ELF symbols carry link
// addresses, which are VAs for paged code and PAs for bare M-mode code.
template <typename URV>
bool whisperClient<URV>::issSelectExcluded(uint64_t virt_addr, uint64_t phys_addr) const {
  for (const auto& [lo, hi] : iss_select_exclude_)
    if ((virt_addr >= lo && virt_addr < hi) || (phys_addr >= lo && phys_addr < hi))
      return true;
  return false;
}

template <typename URV>
void whisperClient<URV>::loadIssSelectExcludes() {
  iss_select_exclude_.clear();
  for (const auto& range : cosim_util::split_string(FLAGS_iss_select_exclude, ",")) {
    auto colon = range.find(':');
    if (range.empty())
      continue;
    if (colon == std::string::npos) {
      cvm::log(cvm::ERROR, "[iss_select] +iss_select_exclude range '{}' is not lo:hi\n", range);
      continue;
    }
    iss_select_exclude_.emplace_back(std::stoull(range.substr(0, colon), nullptr, 0),
                                     std::stoull(range.substr(colon + 1), nullptr, 0));
  }

  if (FLAGS_load != "") {
    std::string cmd = "nm " + FLAGS_load + " 2>/dev/null | grep " + kIssSelectExcludePrefix;
    std::istringstream symbols(cosim_util::exec(cmd.c_str()));
    std::map<std::string, std::pair<uint64_t, uint64_t>> bounds; // name -> (start, end)
    std::map<std::string, unsigned> seen;                          // bit0 start, bit1 end
    std::string line;
    while (std::getline(symbols, line)) {
      std::istringstream fields(line);
      std::string addr, kind, sym;
      if (!(fields >> addr >> kind >> sym) || sym.rfind(kIssSelectExcludePrefix, 0) != 0)
        continue;
      uint64_t value = std::stoull(addr, nullptr, 16);
      std::string body = sym.substr(std::string(kIssSelectExcludePrefix).size());
      static const std::pair<std::string, unsigned> kSuffixes[] = {{"_start", 1}, {"_end", 2}};
      for (const auto& [suffix, bit] : kSuffixes) {
        if (body.size() > suffix.size() && body.compare(body.size() - suffix.size(), suffix.size(), suffix) == 0) {
          std::string name = body.substr(0, body.size() - suffix.size());
          (bit == 1 ? bounds[name].first : bounds[name].second) = value;
          seen[name] |= bit;
        }
      }
    }
    for (const auto& [name, bits] : seen) {
      if (bits != 3) {
        cvm::log(cvm::ERROR, "[iss_select] {}{} has no matching {} symbol\n", kIssSelectExcludePrefix, name,
                 bits == 1 ? "_end" : "_start");
        continue;
      }
      iss_select_exclude_.push_back(bounds[name]);
    }
  }

  for (const auto& [lo, hi] : iss_select_exclude_)
    cvm::log(cvm::MEDIUM, "[iss_select] Excluding [{:#x}, {:#x})\n", lo, hi);
}

template <typename URV>
void whisperClient<URV>::collectRands(HartInfo& h) {

  auto hart = h.hart;
  // do free run for num_free_steps
  if (h.steps < h.num_free_steps) {
    unsigned steps;
    if (FLAGS_num_harts == 1)
      steps = h.num_free_steps - h.steps;
    else
      steps = FLAGS_whisper_deterministic;
    bool stop;
    hart->runSteps(steps, stop, nullptr);
  }

  // start collecting data
  uint32_t deterministic = 0;
  uint32_t max_steps = (ncores_ > 1) ? FLAGS_whisper_deterministic : 10000;
  while ((deterministic++ < max_steps) && !h.stopped()) {
    uint64_t virt_pc, curr_pc, phys_pc, curr_phys_pc, virt_addr, phys_addr, value;
    uint32_t inst, curr_inst;
    bool is_special = false, is_trap = false, is_branch_taken = false;
    AddrType type = NONE;
    std::string disasm, curr_disasm, instr, curr_instr;
    cvm::rand::uniform_dist<int> rng1;
    std::vector<iss_select_s> iss_ptes_pc, iss_ptes_ld, iss_ptes_st;

    std::vector<std::string> bias_instrs = cosim_util::split_string(FLAGS_iss_select_bias_instr, ",");
    std::unordered_map<int, std::string> priv_map = {{0, "U"}, {1, "S"}, {3, "M"}, {4, "VU"}, {5, "VS"}}; // VS/VU is mode Ored with V<<2
    std::vector<std::string> priv_mode = cosim_util::split_string(FLAGS_iss_select_priv_mode, ",");

    hart->singleStep();
    h.steps++;
    h.remaining_steps--;

    std::vector<std::string> ignore = cosim_util::split_string(FLAGS_iss_select_ignore, ",");
    unsigned exec_priv = unsigned(hart->lastPrivMode());
    bool exec_virt = hart->lastVirtMode();

    virt_pc = hart->lastPc();
    hart->readInst(virt_pc, phys_pc, inst);
    disasm = whisper::disassemble(inst);
    instr = cosim_util::get_nth_word(disasm, 1);
    cvm::log(cvm::FULL, "Hart:{} PC: 0x{:x} Inst: 0x{:x} disasm:{} Step:{} \n", h.id, virt_pc, inst, instr, h.steps);

    // Trap state is tracked on every step, ahead of the privilege filter, so that an
    // xRET retired in a filtered-out mode still ends the handler.
    // Collection can start part-way through a handler. Until the first trap is seen, an
    // xRET means every step collected so far ran inside that handler.
    // Nested traps (e.g. an ecall from an S-mode handler) are counted so that the inner
    // handler's xRET does not end the outer one.
    bool handler_step = h.trap_depth > 0;
    bool is_xret = instr == "mret" || instr == "sret" || instr == "mnret";
    if (hart->lastInstructionTrapped()) {
      is_trap = true;
      curr_pc = hart->pc();
      hart->readInst(curr_pc, curr_phys_pc, curr_inst);
      curr_disasm = whisper::disassemble(curr_inst);
      curr_instr = cosim_util::get_nth_word(curr_disasm, 1);
      h.trap_depth++;
      h.trap_seen = true;
    } else if (is_xret) {
      if (h.trap_depth == 0 && !h.trap_seen && cosim_util::has_substring(ignore, "trap"))
        h.clear();
      handler_step = handler_step || !h.trap_seen;
      if (h.trap_depth > 0)
        h.trap_depth--;
      h.trap_seen = true;
    }
    if ((handler_step || is_trap) && cosim_util::has_substring(ignore, "trap"))
      continue;

    if (issSelectExcluded(virt_pc, phys_pc))
      continue;

    if (FLAGS_iss_select_priv_mode != "") {
      auto mode = int(exec_priv) | (int(exec_virt) << 2);
      if (std::find(priv_mode.begin(), priv_mode.end(), priv_map[mode]) == priv_mode.end())
        continue;
    }

    if (cosim_util::has_substring(bias_instrs, instr))
      is_special = true;
    if (hart->lastBranchTaken())
      is_branch_taken = true;
    if (hart->lastLdStAddress(virt_addr, phys_addr) && !issSelectExcluded(virt_addr, phys_addr)) {
      type = LOAD;
      if (hart->lastStore(phys_addr, value))
        type = STORE;
    }

    // Page Table entries
    if ((cosim_util::has_substring(bias_instrs, "pte")) ||
        (!cosim_util::has_substring(cosim_util::split_string(FLAGS_iss_select_ignore, ","), "pte"))) {
      for (int i = 0; i < 2; i++) { //  page crossing
        std::vector<uint64_t> ptes;
        hart->getPageTableWalkEntries(true /*isinstr*/, i, ptes);
        for (auto& pte_pa : ptes)
          iss_ptes_pc.emplace_back(PC, instr, virt_pc, pte_pa, exec_priv, exec_virt, true);
        hart->getPageTableWalkEntries(false, i, ptes);
        for (auto& pte_pa : ptes) {
          if (type == LOAD)
            iss_ptes_ld.emplace_back(type, instr, virt_pc, pte_pa, exec_priv, exec_virt, true);
          else
            iss_ptes_st.emplace_back(type, instr, virt_pc, pte_pa, exec_priv, exec_virt, true);
        }
      }
    }

    // add PCs to randoms
    if (is_special || is_trap || is_branch_taken || (rng1() % 100 < 30)) {
      h.pc.emplace_back(PC, instr, virt_pc, phys_pc, exec_priv, exec_virt);
      if (is_trap)
        h.pc.emplace_back(PC, curr_instr, curr_pc, curr_phys_pc, unsigned(hart->privilegeMode()), hart->virtMode());
      for (auto& iss_pte : iss_ptes_pc)
        if (rng1() % 100 < 25)
          h.pc.emplace_back(PC, iss_pte.disasm, iss_pte.virt_addr, iss_pte.phys_addr, iss_pte.priv, iss_pte.virt, true);
    }

    if (type == LOAD) {
      h.ld.emplace_back(type, instr, virt_addr, phys_addr, exec_priv, exec_virt);
      for (auto& iss_pte : iss_ptes_ld)
        if (rng1() % 100 < 25)
          h.ld.emplace_back(LOAD, iss_pte.disasm, iss_pte.virt_addr, iss_pte.phys_addr, iss_pte.priv, iss_pte.virt, true);
    } else if (type == STORE) {
      h.st.emplace_back(type, instr, virt_addr, phys_addr, exec_priv, exec_virt);
      for (auto& iss_pte : iss_ptes_st)
        if (rng1() % 100 < 25)
          h.st.emplace_back(STORE, iss_pte.disasm, iss_pte.virt_addr, iss_pte.phys_addr, iss_pte.priv, iss_pte.virt, true);
    }
    h.uniqify();
    if ((h.ld.size() >= FLAGS_iss_select_num_randload &&
         h.st.size() >= FLAGS_iss_select_num_randstore &&
         h.pc.size() >= FLAGS_iss_select_num_randpc) ||
        (FLAGS_iss_select_num_rand > 0 &&
         h.ld.size() + h.st.size() + h.pc.size() >= FLAGS_iss_select_num_rand))
      h.done = true;
  }
}

template <typename URV>
int whisperClient<URV>::processStandaloneInfo() {

  if (FLAGS_iss_select_num_randpc == 0 &&
      FLAGS_iss_select_num_randload == 0 &&
      FLAGS_iss_select_num_randstore == 0 &&
      FLAGS_iss_select_num_rand == 0)
    return 0;

  cvm::log(cvm::HIGH, "Processing Standalone Information\n");
  loadIssSelectExcludes();
  std::vector<std::string> bias_instrs = cosim_util::split_string(FLAGS_iss_select_bias_instr, ",");
  std::unordered_map<int, std::string> priv_map = {{0, "U"}, {1, "S"}, {3, "M"}, {4, "VU"}, {5, "VS"}}; // VS/VU is Mode ORed with V<<2
  std::vector<std::string> priv_mode = cosim_util::split_string(FLAGS_iss_select_priv_mode, ",");
  std::shared_ptr<WdRiscv::Session<URV>> session_iss;
  std::shared_ptr<WdRiscv::System<URV>> system_iss;
  WdRiscv::Args args_iss = WdRiscv::Args();
  bool ok = constructSystem(session_iss, system_iss, args_iss, FLAGS_num_harts, true);
  if (!ok) {
    cvm::log(cvm::ERROR, "Couldn't construct system for Standalone processing\n");
    return 1;
  }

  for (unsigned i = 0; i < FLAGS_num_harts; i++) {
    HartInfo h;
    h.id = i;
    h.hart = system_iss->ithHart(i).get();
    h.total_instrs = system_->ithHart(i).get()->getInstructionCount();
    h.num_free_steps = uint64_t((h.total_instrs * FLAGS_iss_select_test_stage_pct) / 100);
    URV mhartid = i;
    h.mhartid = h.hart->peekCsr(WdRiscv::CsrNumber::MHARTID, mhartid) ? uint64_t(mhartid) : uint64_t(i);
    rand_addrs_map_[i] = h;
  }

  unsigned harts_done = 0;
  while (harts_done < (FLAGS_eot == "tohost_all" ? FLAGS_num_harts : 1)) {
    harts_done = 0;
    for (auto& [i, h] : rand_addrs_map_) {
      cvm::log(cvm::FULL, "Collecting ISS data for Hart:{}\n", i);
      collectRands(h);
      harts_done += h.done;
    }
  }

  auto fill = [&](AddrType filter, uint32_t num, HartInfo& h) {
    if (!num)
      return;
    std::vector<iss_select_s> rands;
    if (filter == PC) {
      rands = h.pc;
    } else if (filter == LOAD) {
      rands = h.ld;
    } else if (filter == STORE) {
      rands = h.st;
    } else if (filter == NONE) {
      rands.insert(rands.end(), h.pc.begin(), h.pc.end());
      rands.insert(rands.end(), h.ld.begin(), h.ld.end());
      rands.insert(rands.end(), h.st.begin(), h.st.end());
    }
    cvm::rand::uniform_dist<int> rng1;
    while (num && rands.size()) {
      int rand_idx = rng1() % rands.size();
      h.rand_addrs.push_back(rands[rand_idx]);
      cvm::log(cvm::MEDIUM, "[iss_select] Type: {}, IsFetch: {} VA: {:#x} PA: {:#x} Disasm:{}\n", rands[rand_idx].type, rands[rand_idx].is_fetch, rands[rand_idx].virt_addr, rands[rand_idx].phys_addr, rands[rand_idx].disasm);
      rands.erase(std::remove(rands.begin(), rands.end(), rands[rand_idx]), rands.end());
      num--;
    }
  };

  for (auto& [i, h] : rand_addrs_map_) {
    fill(PC, FLAGS_iss_select_num_randpc, h);
    fill(LOAD, FLAGS_iss_select_num_randload, h);
    fill(STORE, FLAGS_iss_select_num_randstore, h);
    fill(NONE, FLAGS_iss_select_num_rand, h);
    cvm::log(cvm::MEDIUM, "Total ISS SELECTS: {} hart:{}\n", h.rand_addrs.size(), i);
    h.clear();
  }
  return 0;
}
