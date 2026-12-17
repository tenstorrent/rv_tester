// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

#include <cstdlib>
#include <string_view>
#include <chrono>

#include "rv_tester_crash_handler.hpp"
#include "cvm/plusargs.hpp"
#include "cvm/registry.hpp"
#include "cvm/topology_defs.hpp"
#include "cvm/callbacks.hpp"
#include "cvm/logger.hpp"
#include "cvm/random.hpp"
#include "common/memmap.h"
#include "common/pcg_random.hpp"
#include "rv_tester_transactions.hpp"
#include "rv_tester_structs.h"
#include "sysmod_plusargs.h"
#include <fmt/format.h>
#include "eot_plusargs.h"
#include "pmu/pmu_plusargs.h"
#include "src/transactors/axi_sw/eam.hpp"
#include "svdpi.h"

static bool validate_ge0(const char* flagname, const int value) {
  if (value < 0) {
    cvm::log(cvm::NONE, "Invalid value for +{}={}, must be >= 0\n", flagname, value);
    return false;
  }
  return true;
}
static bool validate_debug_cycle_off(const char* flagname, const uint64_t value);

// +dyn_clk_switch_profile values
static constexpr int CLK_SWITCH_ASCENDING = 0;
static constexpr int CLK_SWITCH_RANDOM = 1;
static constexpr int CLK_SWITCH_DESCENDING = 2;
static bool validate_dyn_clk_switch_profile(const char* flagname, const int value) {
  if (value < CLK_SWITCH_ASCENDING || value > CLK_SWITCH_DESCENDING) {
    cvm::log(cvm::NONE, "Invalid value for +{}={}, must be 0 (ascending), 1 (random) or 2 (descending)\n", flagname, value);
    return false;
  }
  return true;
}

DEFINE_int32(perf_period, 0, "cycles to wait to report clock performance");
DEFINE_int32(quiesce_timeout, 2000, "cycles to wait for quiesce after the CVM drain window ends (0 = no timeout)");
DEFINE_int32(flush_timeout, 30000, "cycles to wait after flush is initiated before calling $finish");
DEFINE_bool(terminate_call_finish, true, "Call $finish on sim termination");
DEFINE_int32(num_reruns, 0, "Rerun the same test this many times, to test test chaining for emulation. The test is run for a total of N+1 times.");
DEFINE_bool(trace_en, false, "Set this while running trace test");
DEFINE_bool(overlay_mmr_en, false, "Set this while running overlay test");
DEFINE_bool(jtag_en, false, "Set this while running jtag test");
DEFINE_bool(smc_sweep_test, false, "Set this while running small core sram sweep test");
DEFINE_int32(ndmreset_ack_delay, 0, "Delay after which ndmreset ack is asserted");
DEFINE_bool(time_mtime_sync_enable, true, "Enable time and mtime sync check");
DEFINE_int32(trace_timeout, 60000, "trace test end timeout after to host end call");
DEFINE_int32(freq_switch_ncycles, 5000, "Switch clk frequencies after freq_switch_ncycles");
DEFINE_int32(clk_profile, 0, "Clk profile to drive various clocks");
DEFINE_bool(dyn_clk_switch, false, "Enable dynamic clk switching");
DEFINE_int32(dyn_clk_switch_profile, 0, "Order in which +dyn_clk_switch visits profiles 1..N: 0 = ascending (1, 2, ..., N, 1), 1 = random profile other than the current one (from +seed), 2 = descending (N, ..., 1, N)");
DEFINE_validator(dyn_clk_switch_profile, &validate_dyn_clk_switch_profile);
DEFINE_bool(clk_profile_timeout_scale, true, "Under +dyn_clk_switch, rescale max_cycle, max_stall_cycle and quiesce_timeout from their +clk_profile values on every clock profile change");
DEFINE_validator(num_reruns, &validate_ge0);
DEFINE_string(gen_clocks_verbosity, "HIGH", "verbosity at which to generate clocks with cvm::logger prints");
DEFINE_string(gen_timestamp_verbosity, "HIGH", "verbosity at which to generate timestamps with cvm::logger prints");

DEFINE_string(cvm_debug_verbosity, "DEBUG", "Change the verbosity during the test for certain cycles during the test");
DEFINE_uint64(cvm_debug_cycle_on, 0, "TB cycle on which to change the verbosity to cvm_debug_verbosity");
DEFINE_uint64(cvm_debug_cycle_off, 0, "TB cycle off which to change the verbosity back to cvm_verbosity");
DEFINE_validator(cvm_debug_cycle_off, &validate_debug_cycle_off);
DEFINE_int32(assertion_test_cycle, 0, "If non-zero, assert false on this cycle. Used for testing assertion infrastructure.");
DEFINE_bool(offline_dpi_replay, false, "Set to true to run captured offline DPI function calls while running a zdpireport replay");
DEFINE_bool(monitor, true, "Enable monitoring in different checkers - useful for no_rvfi runs");
DEFINE_bool(offline_dpi, false, "Enable OFFLINE DPI capture for emulation");
DEFINE_bool(offline_dpi_test, false, "Enable OFFLINE DPI capture for test mode for simulation");
DEFINE_string(test_start_label, "", "Actual test starts from here(after kernel and initial setup), in case of MP, provide comma separated labels for each hart"); // used in SOT
DEFINE_bool(warm_reset_directed_en, false, "enable warm reset directed");
DEFINE_string(logger_error_prefix, "Error: ", "Prefix prepended to every cvm::ERROR log message");

static bool validate_debug_cycle_off(const char* flagname, const uint64_t value) {
  if ((value == 0) && (FLAGS_cvm_debug_cycle_on > 0))
    FLAGS_cvm_debug_cycle_off = -1;
  if ((value > 0) && (FLAGS_cvm_debug_cycle_on >= value)) {
    cvm::log(cvm::NONE, "Invalid value for +{}={}, must be greater than cvm_debug_cycle_on={}\n", flagname, value, FLAGS_cvm_debug_cycle_on);
    return false;
  }
  return true;
}

extern "C" void rv_tester_terminate();
extern "C" void rv_tester_set_address_map(std::uint32_t i, std::uint64_t start_addr, std::uint64_t end_addr, std::uint32_t device);
// DPI export from rv_tester.sv. Referenced here so the AXI library does not
// carry an undefined symbol into testbenches that omit rv_tester.
extern "C" std::uint64_t rv_tester_get_clocks();

namespace {
svScope eam_rv_tester_scope = nullptr;

std::uint64_t read_rv_tester_cycles() {
  if (eam_rv_tester_scope == nullptr)
    return 0;
  const svScope prev = svSetScope(eam_rv_tester_scope);
  const std::uint64_t now = rv_tester_get_clocks();
  if (prev != nullptr)
    svSetScope(prev);
  return now;
}
} // namespace

static bool check_called;
static bool all_domains_shutdown;
class logger_instrument {

public:
  logger_instrument(cvm::topology::loc_t loc, unsigned) : loc(loc) {};

  static void install_prefix() {
    cvm::set_logger_prefix([](cvm::verbosity_level v) -> std::string_view {
      prefix = (timestamp) ? "[" + std::to_string(timestamp) + "ps]" : "";
      prefix += (clock) ? "[" + std::to_string(clock) + "] " : "";
      if (v == cvm::ERROR)
        prefix += FLAGS_logger_error_prefix;
      return prefix;
    });
  }

  void configure() {
    clock = 0;
    timestamp = 0;

    install_prefix();

    cvm::registry::messenger.connect<rv_tester_transactions::logger::cycle<>>(loc, [](const auto& c) { clock = c.clock; });
    cvm::registry::messenger.connect<rv_tester_transactions::logger::timestamp<>>(loc, [](const auto& t) { timestamp = t.timeval; });
  }

  void check() {
    // we want this to be low prio and async so it goes behind existing rvfi transactions in the queue
    // because of QoS this could have been seen before all rvfi transactions up to this instruction were processed
    cvm::registry::messenger.signal_async<rv_tester::terminate_called>(loc, rv_tester::terminate_called{}, cvm::messenger::lowest_priority);
    if (!FLAGS_offline_dpi_replay) {
      cvm::registry::messenger.signal_async<rv_tester::terminate_called>(loc, rv_tester::terminate_called{}, cvm::messenger::lowest_priority);
      cvm::registry::callbacks.push(
          scope,
          []() {
            return rv_tester_terminate();
          });
    }
  }

  static void set_scope(svScope s) { scope = s; };

private:
  static svScope scope;
  static std::string prefix;
  static uint64_t clock;
  static uint64_t timestamp;
  cvm::topology::loc_t loc;
};

// Own stream for +dyn_clk_switch_profile=1, so other components' draws do not change the switch order
static pcg32 clk_profile_rng;

extern "C" {

void eam_register_scope() {
  eam_rv_tester_scope = svGetScope();
  eam::instance().set_cycle_source(read_rv_tester_cycles);
}

void dpi_rv_tester_keeper_send_data(svBit data) {
  cvm::log(cvm::LOW, "[RVFI] keeper send data = {}\n", data);
  return;
}

int rv_tester_perf_calc(int init, int reset_done, int terminate, std::uint64_t clocks) {
  //cvm::log(cvm::NONE, "rv_tester_perf_calc(init={} terminate={}  clocks={})\n", init,terminate,clocks);
  static std::chrono::time_point<std::chrono::high_resolution_clock> zero_time;
  static std::chrono::time_point<std::chrono::high_resolution_clock> start_time;
  static std::chrono::time_point<std::chrono::high_resolution_clock> end_time;
  static std::chrono::time_point<std::chrono::high_resolution_clock> rstdone_time;
  int pcps, tcps, period;
  static std::uint64_t first_clk, rdone_clk;
  static std::uint64_t last_clk;

  end_time = std::chrono::high_resolution_clock::now();

  if (init == 1) {
    first_clk = clocks;
    last_clk = clocks;
    zero_time = end_time;
    start_time = end_time;
    return (1);
  }

  if (reset_done == 1) {
    auto rduration = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - zero_time).count();
    pcps = 0;
    period = clocks - first_clk;
    rstdone_time = end_time;
    rdone_clk = clocks;
    if (rduration > 0) {
      pcps = (int)(period / rduration);
    }
    cvm::log(cvm::NONE, "time={}  reset_performance_khz\": {}\n", clocks, pcps);
    start_time = end_time;
    last_clk = clocks;
    return (1);
  }

  if (terminate == 1) {
    auto tduration = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - rstdone_time).count();
    period = clocks - rdone_clk;
    if (tduration > 0) {
      tcps = (int)(clocks / tduration);
    }
    cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"exec_performance_khz\": {}}}\n", tcps);

    tduration = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - zero_time).count();
    tcps = 0;
    period = clocks - first_clk;
    if (tduration > 0) {
      tcps = (int)(clocks / tduration);
    }
    cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"test_performance_khz\": {}}}\n", tcps);
    last_clk = clocks;
    start_time = end_time;
    return (1);
  }

  auto pduration = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time).count();
  pcps = 0;
  if (pduration > 0) {
    period = clocks - last_clk;
    pcps = (int)(period / pduration);
  }
  cvm::log(cvm::NONE, "time:{}  period_performance_khz\": {}\n", clocks, pcps);
  start_time = end_time;
  last_clk = clocks;
  return (1);
}

int rv_tester_init() {
  // Re-install our crash handlers here (the earliest DPI call) so we sit on top
  // of any signal handlers the simulator installed during its own startup
  // (e.g. VCS's SIGSEGV tracer). Our handler dumps first, then chains to the
  // simulator's handler. The load-time install still covers earlier crashes.
  rv_tester_install_crash_handlers();
  cvm::log(cvm::NONE, "[plusargs] Parsing...\n");
  cvm::plusargs::parse();
  logger_instrument::install_prefix();

  return 0;
}

void rv_tester_set_seed() {
  cvm::log(cvm::NONE, "[random] +seed={}\n", FLAGS_seed);
  cvm::rand::seed(FLAGS_seed);
  clk_profile_rng.seed(FLAGS_seed);
}

void rv_tester_parse_memmap(std::uint32_t no_addr_rules, int /*num_ways*/, int /*num_sets*/, int /*num_blocks*/, int /*addr_width*/, int /*data_width*/) {

  std::map<std::string, memmap_entry_t> m;
  if (!memmap::instance().get(m))
    return;
  if (m.size() > no_addr_rules) {
    cvm::log(cvm::ERROR, "Test specifying more address rules ({}) than in sv ({})\n", m.size(), no_addr_rules);
    return;
  }

  std::uint32_t i = 0;
  for (const auto& it : m) {
    const auto& e = it.second;
    rv_tester_set_address_map(i, e.base, e.end, e.type != "memory");
    i++;
  }
  for (; i < no_addr_rules; i++) {
    rv_tester_set_address_map(i, 1, 1, 1);
  }
}

void rv_tester_build_registry() {
  check_called = false;
  all_domains_shutdown = false;
  cvm::registry::build();
  cvm::registry::configure();
}

void rv_tester_domain0_build_registry() {
  check_called = false;
  // A rerun after an all-domain shutdown (e.g. unconditional_terminate) must rebuild every domain before configure().
  if (all_domains_shutdown)
    cvm::registry::build();
  else
    cvm::registry::build_domain(0);
  all_domains_shutdown = false;
  cvm::registry::configure();
}

uint8_t rv_tester_shutdown_registry(bool all_domains) {
  if (!check_called) {
    cvm::log(cvm::NONE, "[registry] check...\n");
    cvm::registry::check();
    check_called = true;
    cvm::registry::messenger.signal<rv_tester::registry_shutdown>(cvm::topology::get_from_type("PLATFORM", 0), rv_tester::registry_shutdown{});
  }

  if (all_domains) {
    cvm::log(cvm::NONE, "[registry] shutdown all domains...\n");
    all_domains_shutdown = cvm::registry::shutdown();
    return all_domains_shutdown;
  }
  cvm::log(cvm::NONE, "[registry] shutdown domain:0 (GENERAL)...\n");
  return cvm::registry::shutdown_domain(0);
}

uint8_t rv_tester_flush_callbacks() {
  cvm::registry::callbacks.flush();
  // force verilator to serialize
  return true;
}

void rv_tester_cvm_error() {
  if (!check_called) {
    cvm::registry::check();
  }
}

void rv_tester_clk_profile_error(const int profile, const int max_profile) {
  cvm::log(cvm::ERROR, "+clk_profile={} is outside the clock profile table (0..{})\n", profile, max_profile);
}

// Next +dyn_clk_switch profile after current, in the +dyn_clk_switch_profile order: ascending (N wraps
// to 1), a random profile other than current (any of 1..num_profiles when leaving profile 0), or
// descending (1 and 0 wrap to N)
uint32_t rv_tester_next_clk_profile(const uint32_t current, const uint32_t num_profiles) {
  switch (FLAGS_dyn_clk_switch_profile) {
  case CLK_SWITCH_RANDOM: {
    if (current == 0 || current > num_profiles) {
      return 1 + clk_profile_rng() % num_profiles;
    }
    const uint32_t profile = 1 + clk_profile_rng() % (num_profiles - 1);
    return profile >= current ? profile + 1 : profile;
  }
  case CLK_SWITCH_DESCENDING:
    return current <= 1 ? num_profiles : current - 1;
  default:
    return current == num_profiles ? 1 : current + 1;
  }
}

void rv_tester_cvm_error_handler() {
  logger_instrument::set_scope(svGetScope());
  cvm::set_logger_handler(cvm::ERROR, rv_tester_cvm_error);
}

void rv_tester_transactions_dpi_init_domain_1() {
  cvm::log(cvm::MEDIUM, "Streaming DPI init\n");
  char* env_var = std::getenv("ZEBU_OFFLINE_DPI");
  if ((env_var != nullptr && std::string(env_var) == "1")) {
    cvm::log(cvm::NONE, "[streaming_dpi] initializing offline dpi\n");
    rv_tester_init();

    // override flags in offline mode
    FLAGS_offline_dpi_replay = true;
    FLAGS_sysmod_terminate = false;
    FLAGS_signal_async = false;
    FLAGS_perf = false;
    FLAGS_offline_dpi = false;

    rv_tester_cvm_error_handler();
    rv_tester_build_registry();
  }
}

void rv_tester_streaming_dpi_shutdown() {
  cvm::log(cvm::HIGH, "Streaming DPI shutdown\n");
  if (!FLAGS_offline_dpi_replay) {
    return;
  }
  cvm::log(cvm::NONE, "[streaming_dpi] shutting down registry\n");
  if (!rv_tester_shutdown_registry(true)) {
    cvm::log(cvm::ERROR, "[streaming_dpi] failed to shutdown registry\n");
  }
}

void rv_tester_clock_monitor(const uint64_t clocks, const uint32_t clock_mode) {
  cvm::log(cvm::MEDIUM, "[{}] [CLOCK_MONITOR]: clock_mode={}\n", clocks, clock_mode);
}
}

svScope logger_instrument::scope;
std::string logger_instrument::prefix;
uint64_t logger_instrument::clock;
uint64_t logger_instrument::timestamp;

REGISTRY_register(logger_instrument, TOP.PLATFORM, 0);
