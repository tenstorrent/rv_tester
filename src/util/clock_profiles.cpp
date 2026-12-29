// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

#include "rv_tester_util/clock_profiles.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>
#include "cvm/logger.hpp"
#include "cvm/plusargs.hpp"

namespace {

std::vector<std::vector<uint32_t>> freq_table;

enum class counting_clk { tb,
                          core };

struct scaled_timeout {
  const char* flag;
  counting_clk clk;
  // The limit is compared with the TB cycle count since reset: at a switch, carry the unused part
  // of the budget into the new profile instead of rescaling the whole limit from the base.
  bool carry;
  uint64_t base = 0;
  uint64_t scaled = 0;
  double scale = 1.0;
};

std::array<scaled_timeout, 3> scaled_timeouts{{
    {"max_cycle", counting_clk::tb, true},
    {"max_stall_cycle", counting_clk::core, false},
    {"quiesce_timeout", counting_clk::tb, false},
}};

double timeout_scale(const uint32_t profile, const uint32_t start_profile, const uint32_t clk) {
  const auto& ref = freq_table[start_profile];
  const auto& cur = freq_table[profile];
  if (clk >= ref.size() || clk >= cur.size() || ref[clk] == 0 || cur[clk] == 0) {
    return 1.0;
  }
  const double counting_ratio = static_cast<double>(cur[clk]) / ref[clk];
  double scale = 1.0;
  for (size_t c = 0; c < std::min(ref.size(), cur.size()); c++) {
    if (ref[c] != 0 && cur[c] != 0) {
      scale = std::max(scale, counting_ratio * ref[c] / cur[c]);
    }
  }
  return scale;
}

void rescale(scaled_timeout& timeout, const uint32_t profile, const double scale, const uint64_t tb_cycles) {
  gflags::CommandLineFlagInfo info;
  if (!gflags::GetCommandLineFlagInfo(timeout.flag, &info)) {
    return;
  }
  const long long current = std::strtoll(info.current_value.c_str(), nullptr, 10);
  if (current <= 0) {
    return;
  }
  // A value other than the last one written here was set by the command line or another component
  if (static_cast<uint64_t>(current) != timeout.scaled) {
    timeout.base = static_cast<uint64_t>(current);
    timeout.scale = 1.0;
  }
  uint64_t scaled;
  if (timeout.carry) {
    // Cycles left in the old profile, converted to the new profile's rate. Cycles already spent stay spent,
    // so a switch to a faster profile does not take back time the test has already used.
    const uint64_t limit = static_cast<uint64_t>(current);
    const uint64_t left = limit > tb_cycles ? limit - tb_cycles : 0;
    scaled = tb_cycles + static_cast<uint64_t>(std::llround(static_cast<double>(left) * scale / timeout.scale));
  } else {
    scaled = static_cast<uint64_t>(std::llround(static_cast<double>(timeout.base) * scale));
  }
  timeout.scale = scale;
  if (gflags::SetCommandLineOption(timeout.flag, std::to_string(scaled).c_str()).empty()) {
    cvm::log(cvm::ERROR, "+{}={} scaled for clock profile {} does not fit the flag\n", timeout.flag, scaled, profile);
    return;
  }
  timeout.scaled = scaled;
  if (scaled != static_cast<uint64_t>(current)) {
    cvm::log(cvm::MEDIUM, "clock profile {}: +{} scaled from {} to {}\n", profile, timeout.flag, current, scaled);
  }
}

} // namespace

namespace rv_tester::clocks {

uint32_t num_profiles() { return freq_table.empty() ? 0 : static_cast<uint32_t>(freq_table.size() - 1); }

uint32_t nclks() { return freq_table.empty() ? 0 : static_cast<uint32_t>(freq_table.front().size()); }

uint32_t freq_mhz(const uint32_t profile, const uint32_t clk) {
  if (profile >= freq_table.size() || clk >= freq_table[profile].size()) {
    cvm::log(cvm::ERROR, "clock profile {} clock {} is outside the registered {}x{} frequency table\n", profile,
             clk, freq_table.size(), nclks());
    return 0;
  }
  return freq_table[profile][clk];
}

} // namespace rv_tester::clocks

extern "C" void rv_tester_set_clock_freq(const uint32_t profile, const uint32_t clk, const uint32_t freq_mhz) {
  if (freq_table.size() <= profile) {
    freq_table.resize(profile + 1);
  }
  if (freq_table[profile].size() <= clk) {
    freq_table[profile].resize(clk + 1);
  }
  freq_table[profile][clk] = freq_mhz;
}

extern "C" void rv_tester_scale_timeouts(const uint32_t profile, const uint32_t start_profile, const uint32_t tb_clk,
                                         const uint32_t core_clk, const uint64_t tb_cycles) {
  if (profile >= freq_table.size() || start_profile >= freq_table.size()) {
    return;
  }
  for (auto& timeout : scaled_timeouts) {
    rescale(timeout, profile,
            timeout_scale(profile, start_profile, timeout.clk == counting_clk::tb ? tb_clk : core_clk), tb_cycles);
  }
}
