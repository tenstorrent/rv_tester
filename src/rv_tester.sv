// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

module rv_tester
  import rv_tester_params::*,
    pmu_pkg::INSTRUCTIONS;
  #(
    parameter bit EXTERNAL_CLOCK            = 0,
    parameter CLK_PROFILE_FREQ_MHZ = {NCLKS{32'd0}},
    parameter bit GLITCH_FREE_CLK_SWITCH    = 1,
    parameter int unsigned CVM_DONE_DELAY_CYCLES         = 500,
    parameter int unsigned CVM_DONE_DRAINED_DELAY_CYCLES = 500,
    parameter int unsigned SHUTDOWN_TIMEOUT_CYCLES       = 100000,
    `TOPOLOGY
    ) (
       input clk_ext [NCLKS-1:0],
       `_RV_TESTER_PORTS(output,input)
       );

  longint eot_addr;
  byte    eot_status;
  byte    eot_syscall;

  typedef longint unsigned LU;

  localparam int unsigned NoAddrRules = 100;

  typedef struct packed {
    int unsigned idx;
    logic [topology.TOP.PLATFORM.AXI_SW[AXI_IDX].ADDR_WIDTH-1:0] start_addr;
    logic [topology.TOP.PLATFORM.AXI_SW[AXI_IDX].ADDR_WIDTH-1:0] end_addr;
  } xbar_rule_t;

  logic rv_tester_reset = '1;
  assign rv_tester_reset_ = rv_tester_reset;

  bit rvt_reload_d1, rvt_reload_d2;

  logic fastest_clk;

  if ($bits(CLK_PROFILE_FREQ_MHZ) % (NCLKS * 32) != 0) $error("Error: %m: CLK_PROFILE_FREQ_MHZ width %0d is not a multiple of NCLKS * 32 (%0d)", $bits(CLK_PROFILE_FREQ_MHZ), NCLKS * 32);

  localparam int unsigned NUM_CLK_MODES    = $bits(CLK_PROFILE_FREQ_MHZ) / (NCLKS * 32);
  localparam int unsigned NUM_CLK_PROFILES = NUM_CLK_MODES - 1;
  localparam int unsigned CLK_MODE_W       = NUM_CLK_PROFILES == 0 ? 1 : $clog2(NUM_CLK_MODES);
  localparam bit [NUM_CLK_MODES-1:0][NCLKS-1:0][31:0] CLK_FREQ_MHZ = CLK_PROFILE_FREQ_MHZ;

  if (CLK_FREQ_MHZ == '0) $error("Error: %m: CLK_PROFILE_FREQ_MHZ is not set; pass the clock frequency table to rv_tester");

  function automatic int unsigned find_max_freq(bit [NUM_CLK_MODES-1:0][NCLKS-1:0][31:0] freqs);
    int unsigned max_val = 0;
    foreach (freqs[m, c]) begin
      if (freqs[m][c] > max_val) begin
        max_val = freqs[m][c];
      end
    end
    return max_val;
  endfunction

  localparam int max_clock_freq_overall = find_max_freq(CLK_FREQ_MHZ);

`ifdef PALLADIUM_CAKE1X
  IXCclkgen #(max_clock_freq_overall) uclk (fastest_clk);
`else
  assign fastest_clk = '0;
`endif

  /* verilator lint_off UNOPTFLAT */
  logic [CLK_MODE_W-1:0] clock_mode = '0;
  /* verilator lint_on UNOPTFLAT */
  logic [CLK_MODE_W-1:0] clock_mode_next;
  logic [NUM_CLK_MODES-1:0] mode_clk [NCLKS-1:0];
  int clk_profile = 0;
  int freq_switch_ncycles = 0;
  bit dyn_clk_switch = '0;
  logic [CLK_MODE_W-1:0] clk_switch_next;
  bit rv_tester_reset_d1 = '0;
  bit clk_profile_timeout_scale = '0;
  bit clk_profile_changed = '0;
  bit timeouts_rescaled = '0;

  if (EXTERNAL_CLOCK) begin
    for (genvar c = 0; c < NCLKS; c++) begin
      assign clk[c] = clk_ext[c];
    end
  end else begin
    for (genvar c = 0; c < NCLKS; c++) begin : g_clk
      if (NUM_CLK_PROFILES == 0) begin : g_fixed
        rv_tester_clkgen #(.CLOCK_FREQ_MHZ(CLK_FREQ_MHZ[0][c]), .FASTEST_FREQ_MHZ(max_clock_freq_overall)) clkgen(.clk(clk[c]), .fastest_clk(fastest_clk));
      end else if (GLITCH_FREE_CLK_SWITCH) begin : g_glitch_free
        logic [NUM_CLK_MODES-1:0] mode_sel   = NUM_CLK_MODES'(1);
        logic [NUM_CLK_MODES-1:0] mode_en    = NUM_CLK_MODES'(1);
        logic [NUM_CLK_MODES-1:0] mode_clk_q = '0;
        for (genvar m = 0; m < NUM_CLK_MODES; m++) begin : g_mode
          rv_tester_clkgen #(.CLOCK_FREQ_MHZ(CLK_FREQ_MHZ[m][c]), .FASTEST_FREQ_MHZ(max_clock_freq_overall)) clkgen(.clk(mode_clk[c][m]), .fastest_clk(fastest_clk));
        end
        always @(mode_clk[c]) begin
          for (int m = 0; m < NUM_CLK_MODES; m++) begin
            if (mode_clk[c][m] && !mode_clk_q[m]) begin
              mode_sel[m] <= (clock_mode == CLK_MODE_W'(m));
            end
            if (!mode_clk[c][m] && mode_clk_q[m]) begin
              mode_en[m] <= mode_sel[m] && ((mode_en & (mode_sel | mode_clk[c]) & ~(NUM_CLK_MODES'(1) << m)) == '0);
            end
          end
          mode_clk_q <= mode_clk[c];
        end
        assign clk[c] = |(mode_clk[c] & mode_en);
      end else begin : g_muxed
        for (genvar m = 0; m < NUM_CLK_MODES; m++) begin : g_mode
          rv_tester_clkgen #(.CLOCK_FREQ_MHZ(CLK_FREQ_MHZ[m][c]), .FASTEST_FREQ_MHZ(max_clock_freq_overall)) clkgen(.clk(mode_clk[c][m]), .fastest_clk(fastest_clk));
        end
        assign clk[c] = mode_clk[c][clock_mode];
      end
    end
  end

  always_comb begin
    clock_mode_next = clock_mode;
    if (rv_tester_reset || rv_tester_reset_d1 || !dyn_clk_switch) begin
      clock_mode_next = CLK_MODE_W'(clk_profile);
    end else if (freq_switch_ncycles != 0 && (clocks % longint'(freq_switch_ncycles)) == 0) begin
      clock_mode_next = clk_switch_next;
    end
  end

  // Next +dyn_clk_switch profile, chosen in C++ from +dyn_clk_switch_profile when reset releases and on
  // every switch. It is registered because a random choice in always_comb could be drawn more than once
  // per cycle. Tables with fewer than two profiles (emulation) have the same step in every order, so they
  // keep it here and make no DPI call.
  if (NUM_CLK_PROFILES > 1) begin : g_clk_switch_next
    always @(posedge dut_clk[TB_CLK_IDX]) begin
      if (dyn_clk_switch && (rv_tester_reset_d1 || clock_mode_next != clock_mode)) begin
        clk_switch_next <= CLK_MODE_W'(rv_tester_next_clk_profile(32'(clock_mode_next), NUM_CLK_PROFILES));
      end
    end
  end else begin : g_clk_switch_next_ascending
    assign clk_switch_next = (clock_mode == CLK_MODE_W'(NUM_CLK_PROFILES)) ? CLK_MODE_W'(1) : clock_mode + 1'b1;
  end

  always @(posedge dut_clk[TB_CLK_IDX]) begin
    rv_tester_reset_d1 <= rv_tester_reset;
    clock_mode         <= clock_mode_next;
    clk_profile_changed <= dyn_clk_switch && clk_profile_timeout_scale && clock_mode_next != clock_mode;
    if (clock_mode_next != clock_mode) begin
      $display("<%0d> rv_tester: clock_mode %0d -> %0d", clocks, clock_mode, clock_mode_next);
    end
  end

  function automatic int checked_clk_profile(int profile);
    if (profile >= 0 && profile <= int'(NUM_CLK_PROFILES)) return profile;
    rv_tester_clk_profile_error(profile, int'(NUM_CLK_PROFILES));
    return 0;
  endfunction

  import "DPI-C" function void rv_tester_streaming_dpi_shutdown();
  import "DPI-C" function int rv_tester_init(); // dummy return value so that this gets called immediately. need this to happen before any other DPIs are called.
  import "DPI-C" function void rv_tester_set_clock_freq(input int unsigned profile, input int unsigned clk, input int unsigned freq_mhz);
  import "DPI-C" function void rv_tester_clk_profile_error(input int profile, input int max_profile);
  import "DPI-C" function int unsigned rv_tester_next_clk_profile(input int unsigned current, input int unsigned num_profiles);
  import "DPI-C" function void rv_tester_scale_timeouts(input int unsigned profile, input int unsigned start_profile, input int unsigned tb_clk, input int unsigned core_clk);
  import "DPI-C" function void rv_tester_set_seed();
  import "DPI-C" context function void rv_tester_cvm_error_handler();
  import "DPI-C" context function void rv_tester_parse_memmap(int unsigned no_addr_rules, int num_ways, int num_sets, int num_blocks, int addr_width, int data_width);
  import "DPI-C" context function void rv_tester_build_registry();
  import "DPI-C" context function void rv_tester_domain0_build_registry();
  import "DPI-C" function byte unsigned rv_tester_shutdown_registry(bit all_domains);
  import "DPI-C" context function bit rv_tester_flush_callbacks();
  import "DPI-C" context function bit rv_tester_perf_calc(int init, int reset_done, int term, LU clocks);
  import "DPI-C" context function void rv_tester_clock_monitor(LU clocks, int unsigned clock_mode);

  // Captures this scope and installs the TB cycle counter on the EAM.
  import "DPI-C" context function void eam_register_scope();

  localparam int unsigned MaxInFlightReadReq = topology.TOP.PLATFORM.MAX_IN_FLIGHT_READ_REQ;
  localparam int unsigned MaxBeatsPerBurst = topology.TOP.PLATFORM.MAX_BEATS_PER_BURST;
  localparam bit RespDelayModule = 1;

  // Harness-bundle inputs without a consumer in this configuration; read once
  // so the port list shared with the test harness stays intact.
  logic unused_harness_inputs_ok;
  always_comb begin
    unused_harness_inputs_ok = warm_reset_release_hang ^ force_ref_clk ^ (^core_no_fetch);
`ifndef CACHE_MODEL_EN
    for (int i = 0; i < 2; i++)
      unused_harness_inputs_ok ^= (^dfetch_cl_addr[i]) ^ (^writeback_cl_addr[i]) ^
                                  (^writeback_cl_data[i]) ^ (^writeback_cl_mask[i]);
    unused_harness_inputs_ok ^= ^writeback_cl_retained;
    for (int i = 0; i < rv_tester_params::NHARTS; i++)
      unused_harness_inputs_ok ^= (^devict_cl_addr[i]) ^ devict_cl_valid[i] ^ (^flush_cl_addr[i]) ^ flush_cl_valid[i];
`endif
  end

  xbar_rule_t [NoAddrRules-1:0] addr_map;
  bit perf = 1'b0;
  logic sys_reset_any;
  logic shifted_dut_reset_req, shifted_dut_reset_req_d1;
  logic dut_reset_req_d1;
  logic fml_shutdowned;
  logic init_pulse;
  logic warm_reset_pulse;
  int unsigned warm_reset_clocks = 0;
  int unsigned soc_clocks = 0;
  //LU clocks = 0;
  LU axi_clocks;
  bit perf_init_done = 1'b0;       // init done
  bit perf_reset_done = 1'b0;       // reset done
  bit perf_retn  = 1'b0;
  int perf_count  = 0;
  int perf_period = 0;
  int debug_enable = 0;
  bit cb_poll = '0;
  bit cb_success = '1;
  logic call_finish;
  int num_reruns = -1;
  int dm_build_count = 0;

  logic warm_reset_req_d1;
  logic dmi_warm_reset;
  // A reset request counts from its detected edge until the DUT reset it causes, however briefly the requester drives it
  logic reset_req_pending = 1'b0;
  logic reset_req_outstanding;
  assign reset_req_outstanding = warm_reset_now || reset_req_pending;

  int num_builds = -1;

  bit [NHARTS-1:0] poke_event_out;
  bit poke_event_in;
  bit overlay_mmr_en = 1'b0;

  logic terminate_1T = '0;
  logic cvm_done_drained;
  logic quiesce_timed_out;
  logic terminated_1T = '0;
  logic rerun_now;
  rv_tester_pkg::terminate_t rv_tester_error_terminate;
  rv_tester_pkg::terminate_t cosim_terminate [NHARTS-1:0];
  logic cosim_terminate_any;
  logic sysmod_cosim_dmi_terminate;
  longint unsigned instructions = '0;

  int quiesce_counter = 0;
  int quiesce_timeout;
  bit print_terminate_message = '1;
  bit dm_registery_terminate_message = '1;
  int ndmreset_ack_delay = 0;

  int trace_timeout;
  int assertion_test_cycle = 0;

  logic streaming_dpi_shutdowned = 1'b0;

  parameter int unsigned location = cvm_topology_gen::get_location (cvm_topology_gen::mods.TOP.PLATFORM.ID, 0);

  import "DPI-C" context function int cvm_registry_set_scope(int unsigned location);

  bit gen_clocks = '0;
  bit gen_timestamp = '0;
  logic [63:0] current_time;
  int unsigned cvm_verbosity, cvm_debug_verbosity, curr_cvm_verbosity;
  LU cvm_debug_cycle_on = '0;
  LU cvm_debug_cycle_off = '0;

  bit rv_tester_reset_dut_clk;
  bit rv_tester_reset_core_clk_d1;
  bit rv_tester_reset_core_clk_d2;
  bit rv_tester_reset_core_clk_d3;
  logic rv_tester_streaming_dpi_init;
  bit rv_tester_dpi_init_done;

  reg [49:0] dut_reset_req_shift_reg;

  always @(posedge dut_clk[AXI_CLK_IDX] or posedge cold_reset) begin
    /* verilator lint_off SYNCASYNCNET */
    if (cold_reset)
      dut_reset_req_shift_reg <= {50{1'b0}};
    else
      dut_reset_req_shift_reg <= {dut_reset_req_shift_reg[48:0], dut_reset_req};
    /* verilator lint_on SYNCASYNCNET */
  end

  assign shifted_dut_reset_req = dut_reset_req_shift_reg[49];


  // Extract common termination conditions for better readability
  assign sysmod_cosim_dmi_terminate = (sysmod_terminate || cosim_terminate_any || dmi_poll_timeout_terminate) && !sys_reset_any;
  assign core_terminate_conditions = dut_terminate || rv_tester_error_terminate.terminate || sysmod_cosim_dmi_terminate;
`ifdef UVM_MACROS_SVH
  assign terminate           = uvm_done && (core_terminate_conditions || quiesce_counter > 0) && !rv_tester_reset && !warm_reset;
`else    
  assign terminate           = (core_terminate_conditions || quiesce_counter > 0) && !rv_tester_reset && !warm_reset;
`endif   
  assign terminate_now       = (unconditional_terminate && sysmod_terminate) || (cvm_done_drained &&terminate_1T && (quiesced || quiesce_timed_out) && !warm_reset) || dut_terminate || warm_reset_now;

  assign rerun_now           = terminated && !terminated_1T && num_reruns != -1 && ((num_reruns > 0) || (warm_reset_en && (num_resets <= target_num_resets)) || shifted_dut_reset_req);

  assign cvm_done         = quiesce_counter > int'(CVM_DONE_DELAY_CYCLES);  // reuse quiesce counter which starts incrementing after terminate
  assign cvm_done_drained = quiesce_counter > int'(CVM_DONE_DELAY_CYCLES + CVM_DONE_DRAINED_DELAY_CYCLES);

  localparam int CVM_DRAIN_CYCLES = int'(CVM_DONE_DELAY_CYCLES + CVM_DONE_DRAINED_DELAY_CYCLES);
  // Subtraction form avoids 32-bit overflow for large +quiesce_timeout values
  assign quiesce_timed_out = (quiesce_timeout != 0) && (quiesce_counter - CVM_DRAIN_CYCLES >= quiesce_timeout);

  /*
   * Don't put an DPI calls here, zebu gets confused when signals are driven
   * in the same block as zDPI and leads to weird bugs. Eg, triggers on
   * terminated stopped working, and rv_tester_reset stopped being depositable
   * from the tcl shell.
   */
  always @(posedge dut_clk[TB_CLK_IDX]) begin

    rv_tester_reset <= rerun_now;
    clocks          <= clocks + 1;

`ifndef NO_TIMESTAMP
    current_time <= $time;
`else
    current_time <= '0;
`endif

    quiesce_counter <= quiesce_counter + int'(terminate);

`ifdef RV_TESTER_PMCI_ENABLE
    for (int i=0; i<NHARTS; i++) begin
      instructions  <= instructions + LU'(pmci[i][INSTRUCTIONS]);
    end
`endif

    if (rv_tester_reset) begin
      quiesce_counter <= '0;
      instructions    <= '0;
      if (num_resets < 0) begin
        clocks <= '0;
      end
    end
  end

  /*
   * Group all zebu zDPI DPIs here
   * These are run on a separate thread than the slower zebi3
   */
  always @(posedge dut_clk[TB_CLK_IDX]) begin
    if (rv_tester_reset) begin
      streaming_dpi_shutdowned <= 1'b0;
    end
    if (terminated && !streaming_dpi_shutdowned) begin
      // Used for zebu offline DPI to shutdown the registry
      rv_tester_streaming_dpi_shutdown();
      streaming_dpi_shutdowned <= 1'b1;
    end
  end
  always @(posedge dut_clk[TB_CLK_IDX] or posedge rv_tester_dpi_init_done) begin
    if (rv_tester_dpi_init_done) begin
      rv_tester_reset_dut_clk <= 1'b0;
    end
    else begin
      if (rv_tester_reset) begin
        rv_tester_reset_dut_clk <= 1'b1;
      end
    end
  end
  // rv_tester_reset_dut_clk comes in from TB_CLK and is sync-ed to CORE_CLK here
  // rv_tester_streaming_dpi_init occurs on d2=0 and d1=1 is used by rv_tester_transactions to call init funciton
  // rv_tester_dpi_init_done occurs on d3=0 and d2=1 (1 clock after init).  
  // We need this timing to insure init is called before reset is done.
  always @(posedge dut_clk[CORE_CLK_IDX]) begin
    rv_tester_reset_core_clk_d1 <= rv_tester_reset_dut_clk;
    rv_tester_reset_core_clk_d2 <= rv_tester_reset_core_clk_d1;
    rv_tester_reset_core_clk_d3 <= rv_tester_reset_core_clk_d2;
  end
  assign rv_tester_streaming_dpi_init = rv_tester_reset_core_clk_d1 & ~rv_tester_reset_core_clk_d2;
  assign rv_tester_dpi_init_done      = rv_tester_reset_core_clk_d2 & ~rv_tester_reset_core_clk_d3;
  /*
   * 2-way DPI call used to periodically calculate the model performance
   *   - perf_period: controls how often performance measurement it made.
   *       perf_period >  0 : measurement occurs periodically AND at the end of the test (termination)
   *       perf_period <= 0 : measurement only occurs at the end of the test (termination)
   */
  always @(posedge dut_clk[TB_CLK_IDX]) begin
    if (perf_init_done == 1'b0) begin
      if (rv_tester_reset) begin
        perf_count <= perf_period - 32'h1;
        perf_retn  <= rv_tester_perf_calc(1,0,0, clocks);
        perf_init_done <= 1'b1;
        perf_reset_done <= 1'b0;
      end
    end
    else begin
      if (rv_tester_reset == 1'b0) begin
        if (perf_reset_done == 1'b0) begin
          perf_retn  <= rv_tester_perf_calc(0,1,0, clocks);
          perf_reset_done <= 1'b1;
          perf_count <= perf_period - 32'h1;
        end
      end
      else
        if (perf_reset_done == 1'b1) begin
          perf_init_done <= 1'b0;
        end

      if (terminate) begin
        perf_retn  <= rv_tester_perf_calc(0,0,1, clocks);
        perf_init_done <= 1'b0;
      end
      else begin
        if (((perf_count == '0) & (perf_period > '0))) begin
          perf_count <= perf_period - 32'h1;
          perf_retn  <= rv_tester_perf_calc(0,0,0, clocks);
        end
        else begin
          perf_count <= perf_count - 32'h1;
        end
      end
    end
  end

  /*
   * Group all zebu zemi3 DPIs here
   * These are run on a separate thread than the faster zDPI, so make sure
   * these are only run at rv_tester_reset, when no other zDPIs should be
   * called.
   */
  always @(posedge dut_clk[TB_CLK_IDX]) begin

    automatic int _, _cvm_verbosity, _gen_clocks_verbosity, _gen_timestamp_verbosity, _clk_profile;

    if(rerun_now) begin
      $display("<%0d> [RVTESTER]: rerunning test %0d time(s)", clocks, num_reruns);
    end
    if (rv_tester_reset || rvt_reload) begin
      if (rv_tester_reset || (rvt_reload && $test$plusargs("whisper_loadfrom"))) begin
        $display("[RVTESTER]: new test");
        _ = rv_tester_init();
        /* RVDE-31919 CVM_REGISTRY_SET_SCOPE
        * The macro makes zEMI3 insert a 3-state cvm_registry_set_scope service state machine as the first machine in <inst>tester, shifting every other one down a slot.
        * That retiming makes the always block miss the one-cycle deposited rv_tester_reset pulse → reset branch never runs → registry never built → hang at cycle ~11-12 with core_no_fetch stuck high.
        */
        _ = cvm_registry_set_scope(location);
        if (num_resets < 0)
          rv_tester_set_seed();
        rv_tester_cvm_error_handler();
  
        /* verilator lint_off BLKSEQ */
        rv_tester_error_terminate.terminate = '0;
        /* verilator lint_on BLKSEQ */
  
        if (rv_tester_reset) begin
          if(num_builds < 0) begin
            for (int m = 0; m < NUM_CLK_MODES; m++) begin
              for (int c = 0; c < NCLKS; c++) begin
                rv_tester_set_clock_freq(m, c, CLK_FREQ_MHZ[m][c]);
              end
            end
            $display("[RVTESTER]: constructing Full registry");
            rv_tester_build_registry();
            num_builds <= 0;
          end else begin
            $display("[RVTESTER]: constructing registry for domain:0 (without DM Model and others)");
            rv_tester_domain0_build_registry();
          end
          eam_register_scope();
        end
        rv_tester_parse_memmap(NoAddrRules, 0, 0, 0, topology.TOP.PLATFORM.AXI_SW[AXI_IDX].ADDR_WIDTH, topology.TOP.PLATFORM.AXI_SW[AXI_IDX].DATA_WIDTH);
  
        /* verilator lint_off BLKSEQ */
        // zebu bug doesn't allow nested function calls, so create intermediate variables
        // Using nested function calls in cvm as Palladium doesn't support strings
        _cvm_verbosity              = cvm_logger::get_verbosity_from_plusargs("cvm_verbosity");
        _gen_clocks_verbosity       = cvm_logger::get_verbosity_from_plusargs("gen_clocks_verbosity");
        _gen_timestamp_verbosity    = cvm_logger::get_verbosity_from_plusargs("gen_timestamp_verbosity");
        perf_period                 = cvm_plusargs::get_int("perf_period");
        _clk_profile                = cvm_plusargs::get_int("clk_profile");
        /* verilator lint_on BLKSEQ */
  
        eot_addr                        <= cvm_plusargs::get_ulongint("tohost");
        eot_status                      <= 8'd1;
        eot_syscall                     <= '0;
        perf                            <= cvm_plusargs::get_bool("perf") != '0;
        cb_poll                         <= cvm_plusargs::get_bool("cb_async") == '0;
        quiesce_timeout                 <= cvm_plusargs::get_int("quiesce_timeout");
        ndmreset_ack_delay              <= cvm_plusargs::get_int("ndmreset_ack_delay");
        trace_timeout                   <= cvm_plusargs::get_int("trace_timeout");
        freq_switch_ncycles             <= cvm_plusargs::get_int("freq_switch_ncycles");
        clk_profile                     <= checked_clk_profile(_clk_profile);
        dyn_clk_switch                  <= cvm_plusargs::get_bool("dyn_clk_switch") != '0;
        clk_profile_timeout_scale       <= cvm_plusargs::get_bool("clk_profile_timeout_scale") != '0;
        call_finish                     <= cvm_plusargs::get_bool("terminate_call_finish") != '0;
        gen_clocks                      <= _cvm_verbosity >= _gen_clocks_verbosity;
        gen_timestamp                   <= _cvm_verbosity >= _gen_timestamp_verbosity;
        assertion_test_cycle            <= cvm_plusargs::get_int("assertion_test_cycle");
        overlay_mmr_en                  <= cvm_plusargs::get_bool("overlay_mmr_en") != '0;
  
        cvm_verbosity        <= _cvm_verbosity;
        curr_cvm_verbosity   <= _cvm_verbosity;
        cvm_debug_verbosity  <= cvm_logger::get_verbosity_from_plusargs("cvm_debug_verbosity");
        cvm_debug_cycle_on   <= cvm_plusargs::get_ulongint("cvm_debug_cycle_on");
        cvm_debug_cycle_off  <= cvm_plusargs::get_ulongint("cvm_debug_cycle_off");
      end
    end
    else if (cvm_debug_cycle_off > 0) begin
      if (curr_cvm_verbosity != cvm_debug_verbosity && clocks >= cvm_debug_cycle_on && clocks <= cvm_debug_cycle_off) begin
        cvm_logger::set_verbosity(cvm_debug_verbosity);
        curr_cvm_verbosity <= cvm_debug_verbosity;
      end else if (curr_cvm_verbosity != cvm_verbosity && clocks >= cvm_debug_cycle_off) begin
        cvm_logger::set_verbosity(cvm_verbosity);
        curr_cvm_verbosity <= cvm_verbosity;
      end
    end
    if (clk_profile_changed) begin
      rv_tester_scale_timeouts(32'(clock_mode), 32'(clk_profile), TB_CLK_IDX, CORE_CLK_IDX);
      quiesce_timeout <= cvm_plusargs::get_int("quiesce_timeout");
    end
    timeouts_rescaled <= clk_profile_changed;
    num_reruns      <= num_reruns - int'(rerun_now);
    if (num_reruns < 0) begin
      num_reruns  <= cvm_plusargs::get_int("num_reruns");
    end

    rvt_reload_d2 <= rvt_reload_d1;
    rvt_reload_d1 <= rvt_reload;
  end


  /*
   * rv_tester_shutdown_registry could be called at the same time as
   * transactions (axi, cosim, etc). So it's put in a separate always block
   * from the rv_tester_reset group of zemi3 DPI. Otherwise zebu will make
   * rv_tester_shutdown_registry a zemi3 DPI and we'll have thread safety
   * issues with coinciding zDPIs from transactions.
   */
`ifndef PALLADIUM_CAKE1X
`ifndef ZEBU_TRIGGER
  always @(posedge dut_clk[TB_CLK_IDX]) begin
    if (!rv_tester_reset && unconditional_terminate && (cvm_plusargs::get_bool("savepoint_en") != '0))
      sysmod.sysmod_terminate();
  end
`endif
`endif

  always @(posedge dut_clk[TB_CLK_IDX]) begin

    automatic logic shutdowned = '0;
    automatic logic final_terminate = '0;
`ifndef SVA_S_EVENTUALLY_UNSUPPORTED
    fml_shutdowned = 1'b0;
`endif
    if (rv_tester_reset) begin
      print_terminate_message <= '1;
    end
    if(cold_reset) begin //
      dm_registery_terminate_message <= '1;
    end
    if (terminate_now && !terminated) begin

      if (print_terminate_message) begin
        if (warm_reset_now) begin
          $display("<%0d> [RVTESTER]: starting warm reset", clocks);
        end else if (dut_terminate) begin
          $display("<%0d> [RVTESTER]: exiting due to dut_terminate", clocks);
        end else if (quiesced) begin
          $display("<%0d> [RVTESTER]: exiting gracefully", clocks);
        end else if (quiesce_counter == 0) begin
          $display("<%0d> [RVTESTER]: exiting immediately because +quiesce_counter=0", clocks);
        end else begin
          $display("\n<%0d> [RVTESTER]: Error: Waiting to quiesce for more than %0d cycles", clocks, quiesce_timeout);
        end

      end

      // Components that persist across warm resets are torn down only when no rerun is pending
      final_terminate = num_reruns == '0 && !reset_req_outstanding && !shifted_dut_reset_req;
      shutdowned = rv_tester_shutdown_registry(unconditional_terminate || final_terminate) != '0;
`ifndef SVA_S_EVENTUALLY_UNSUPPORTED
      fml_shutdowned = shutdowned;
`endif
      if (!shutdowned) begin
        if (print_terminate_message) begin
          $display("<%0d> [RVTESTER]: Could not shutdown, trying again until timeout", clocks);
        end
        if (quiesce_counter > int'(SHUTDOWN_TIMEOUT_CYCLES))
          $fatal(1, "<%0d> [RVTESTER]: Error: registry not ready to shutdown after %0d cycles", clocks, SHUTDOWN_TIMEOUT_CYCLES);
      end

      if (shutdowned && final_terminate) begin
        $display("INFO_PASS:{\"clocks\": %0d}", clocks);
        $display("INFO_PASS_METRIC:{\"axi_clocks\": %0d}", axi_clocks);
        $display("INFO_PASS_METRIC:{\"instruction_count\": %0d}", instructions);
        $display("INFO_PASS_REGR_METRIC:{\"name\": \"instructions\", \"value\":%0d, \"type\": \"i\", \"action\": \"sum\"}", instructions);

        if (call_finish) begin
          $finish();
        end
      end
      print_terminate_message <= '0;
    end

    terminate_1T <= terminate;
    terminated <= !rv_tester_reset && (terminated || (terminate_now && shutdowned));
    terminated_1T <= terminated;

  end

  // sys_reset per clock domain
  logic sys_reset_pending [NCLKS-1:0];
  logic terminate_sync    [NCLKS-1:0];
  for (genvar c = 0; c < NCLKS; c++) begin
    if (c != TB_CLK_IDX) begin
      rv_tester_cdc_pulse cdc_pulse (
                                     .clk_a (dut_clk[TB_CLK_IDX]),
                                     .clk_b (dut_clk[c]),
                                     .pulse_a (rv_tester_reset),
                                     .pulse_b (sys_reset[c]),
                                     .pulse_pending_or_asserted_a (sys_reset_pending[c])
                                     );

      rv_tester_sync3 terminate_sync3 (
                                       .clk (dut_clk[c]),
                                       .d   (terminate),
                                       .q   (terminate_sync[c])
                                       );

    end else begin
      always_ff @(posedge dut_clk[TB_CLK_IDX]) begin
        sys_reset[c] <= rv_tester_reset;
      end
  assign sys_reset_pending[c] = sys_reset[c];
  assign terminate_sync   [c] = terminate;
end
  end

  // Clock counts
  always_ff @(posedge dut_clk[AXI_CLK_IDX]) begin
    if (dut_reset[AXI_CLK_IDX]) begin
      axi_clocks <= '0;
    end else begin
      axi_clocks <= axi_clocks + 1;
    end
  end

  always_comb begin
    sys_reset_any = '0;
    for (int c = 0; c < NCLKS; c++) begin
      sys_reset_any |= sys_reset_pending[c];
    end
  end

  // soc clock counter
  always @(posedge dut_clk[SOC_CLK_IDX]) begin
    soc_clocks <= soc_clocks + 1;
  end

  // Reset is held at the end of a run so the DPIs quiesce. The harness owns the
  // per-clock-domain dut_reset[] composition; rv_tester only publishes
  // warm_reset_pullup so the harness can extend the hold until pwrmgmt asserts
  // warm_reset.
  logic reset_pullup;
  logic cold_reset_pullup = 1'b0;
  logic warm_reset_pullup_ = 1'b0;
  assign reset_pullup = rv_tester_reset || terminate_now || terminated;
  assign warm_reset_pullup = warm_reset_pullup_;

  assign reset[COLD_RESET_IDX] = cold_reset || cold_reset_pullup;
  assign reset[WARM_RESET_IDX] = warm_reset;

  always@(posedge dut_clk[TB_CLK_IDX]) begin
    if (reset_pullup)
      if (!reset_req_outstanding && !(dut_reset_req || shifted_dut_reset_req))
        cold_reset_pullup <= '1;
      else
        warm_reset_pullup_ <= '1;
    if (warm_reset_now)
      reset_req_pending <= '1;
    if (cold_reset) begin
      cold_reset_pullup <= '0;
      warm_reset_pullup_ <= '0;
      reset_req_pending <= '0;
    end
    if (warm_reset) begin
      warm_reset_pullup_ <= '0;
      reset_req_pending <= '0;
    end
  end

  // posedge on dut_reset_req should trigger a warm reset
  always @(posedge dut_clk[AXI_CLK_IDX]) begin
    dut_reset_req_d1 <= dut_reset_req;
  end

  // Requesters run on any DUT clock; TB_CLK is the fastest clock, so a request held for one cycle of any DUT clock is seen
  always @(posedge dut_clk[TB_CLK_IDX]) begin
    shifted_dut_reset_req_d1 <= shifted_dut_reset_req;
    if (warm_reset_now) begin
      /* verilator lint_off BLKSEQ */
      warm_reset_clocks = soc_clocks;
      /* verilator lint_on BLKSEQ */
    end

    warm_reset_req_d1 <= warm_reset_req;
    warm_reset_now <= (warm_reset_req & ~warm_reset_req_d1) || (shifted_dut_reset_req & ~shifted_dut_reset_req_d1);
  end
  assign dut_reset_req_active = shifted_dut_reset_req && warm_reset_pullup_;

  //ndmreset ack delay logic
  LU ndmreset_ack_clocks;
  logic ndmreset_ack_clocks_latched = 1'b0;
  logic dut_reset_axi_latched = 1'b0;
  logic warm_reset_deasserted = 1'b0;


  always @(posedge dut_clk[TB_CLK_IDX]) begin
    dut_reset_axi_latched <= dut_reset[AXI_CLK_IDX];
    if(cold_reset === 1'b0)begin
      if (ndmreset_ack_clocks_latched && dut_reset_axi_latched && !dut_reset[AXI_CLK_IDX])  begin
        warm_reset_deasserted <= 1'b1;
      end
      if (!dut_reset_req && warm_reset_deasserted)  begin
        ndmreset_ack_clocks_latched <= 1'b0;
        ndmreset_ack <= 1'b0;
        warm_reset_deasserted <= 1'b0;
      end else if (dut_reset_req && !ndmreset_ack_clocks_latched) begin
        ndmreset_ack_clocks <= clocks;
        ndmreset_ack_clocks_latched <= 1'b1;
      end
      /* verilator lint_off WIDTHEXPAND */
      else if (ndmreset_ack_clocks_latched && (clocks >= (ndmreset_ack_clocks + ndmreset_ack_delay))) begin
        /* verilator lint_on WIDTHEXPAND */
        ndmreset_ack <= 1'b1;
      end
    end
    else begin
      ndmreset_ack_clocks_latched <= 1'b0;
      ndmreset_ack <= 1'b0;
    end
  end


`ifdef NEGEDGE_UNSUPPORTED
  always@(posedge dut_clk[TB_CLK_IDX]) begin
`else
    always@(negedge dut_clk[TB_CLK_IDX]) begin
`endif
      if (cb_poll) begin
        /* verilator lint_off BLKSEQ */
        cb_success = rv_tester_flush_callbacks();
        /* verilator lint_on BLKSEQ */
      end
    end

  function void rv_tester_terminate ();
    $display("<%0d> rv_tester_terminate: attempting to terminate", clocks);
    rv_tester_error_terminate.terminate = '1;
  endfunction
  export "DPI-C" function rv_tester_terminate;

  `RV_TESTER_TRANSACTIONS_DOMAIN(1, dut_clk[CORE_CLK_IDX]);
  `RV_TESTER_TRANSACTIONS_DOMAIN(2, dut_clk[AXI_CLK_IDX]);
  `RV_TESTER_TRANSACTIONS_DOMAIN(3, dut_clk[SOC_CLK_IDX]);

  localparam int AXI_CLOCK_PERIOD = CLK_FREQ_MHZ[0][AXI_CLK_IDX] == 0 ? 0 : 1000000 / CLK_FREQ_MHZ[0][AXI_CLK_IDX];
  localparam int JTAG_CLOCK_PERIOD = 10*100;
  localparam int OVERLAY_CLOCK_PERIOD = 2*AXI_CLOCK_PERIOD;
  sysmod #(
           .CLOCK_PERIOD_PS(AXI_CLOCK_PERIOD),
           .JTAG_CLOCK_PERIOD_PS(JTAG_CLOCK_PERIOD),
           .OVERLAY_CLOCK_PERIOD_PS( OVERLAY_CLOCK_PERIOD),
           .SW_CLOCK_UPDATE_PERIOD_PS(SW_CLOCK_PERIOD_PS),
           .NUM(0),
           `TOPOLOGY_CFG,
           `RV_TESTER_TRANSACTIONS_SYSMOD_SOURCE_PARAMS(0)
           ) sysmod (
                     .clk(dut_clk[AXI_CLK_IDX]),
                     .reset(sys_reset[AXI_CLK_IDX]),
                     .aclint_ref_clk(dut_clk[REF_CLK_IDX]),
                     .aclint_ref_reset(sys_reset[REF_CLK_IDX]),
                     .dut_reset_req,
                     .dut_core_reset(dut_reset[CORE_CLK_IDX]),
                     .bootstrap,
                     .dmi_write(dmi_write),
                     .debug_req_vld(DebugReqVld_ANY),
                     .event_triggers(event_triggers),
                     .interrupt,
                     .aclint_ref_pulse(aclint_ref_pulse),
                     .aclint_time_sync(aclint_time_sync),
                     .terminate(sysmod_terminate),
                     `RV_TESTER_TRANSACTIONS_SYSMOD_SOURCE_PORTS(2, 0, 0)
                     );

  assign poke_event_in = (poke_event_out != '0) ? 1'b1 : 1'b0;

  logic [NHARTS-1:0] boot_done;
`ifndef NO_COSIM
 `ifndef CACHE_MODEL_EN
  // Dummy variables to prevent X - props #FIXME : remove later when making cache model default
  logic [51:0] devict_addr;
  logic [51:0] writeback_addr [1:0];
  logic [511:0] writeback_data [1:0];
  logic [63:0] writeback_mask [1:0];
  logic [51:0] dfetch_addr [1:0];
  assign devict_addr = '0;
  for(genvar i = 0; i < 2; i++) begin : no_cache_model_init
    assign writeback_addr[i] = '0;
    assign writeback_data[i] = '0;
    assign writeback_mask[i] = '0;
    assign dfetch_addr[i] = '0;
  end
 `endif
  for (genvar c = 0; c < NHARTS; c++) begin: cosim_inst
    cosim #(
            .NUM(c),
            .NRET(NRETS[c]),
            .NREAD(NREADS[c]),
            .NINSERT(NINSERTS[c]),
            .NWRITE(NWRITES[c]),
            .NBYPASS(NBYPASSES[c]),
            .NIFETCH(NIFETCHES[c]),
            .NIEVICT(NIEVICTS[c]),
            .NDECODE(NDECODES[c]),
            .NCSRI(MAX_NCSRI),
            .NoAddrRules(NoAddrRules),
            .rule_t(xbar_rule_t),
            `TOPOLOGY_CFG,
            `RV_TESTER_TRANSACTIONS_COSIM_SOURCE_PARAMS(0)
            ) cosim (
                     .tb_clk(dut_clk[TB_CLK_IDX]),
                     .clk(dut_clk[CORE_CLK_IDX]),
                     .reset(sys_reset[TB_CLK_IDX] | reset_window),
                     .dut_core_reset(dut_reset[CORE_CLK_IDX]),
                     .dut_reset(dut_reset[TB_CLK_IDX]),
                     .clocks,
                     .rvt_reload_d2,
                     .timeouts_rescaled,
                     .rvfi(rvfi[NRETS_CUMSUM[c] +: NRETS[c]]),
                     .csri(csri[c]),
                     .mcmi_read(mcmi_read[NREADS_CUMSUM[c] +: NREADS[c]]),
                     .mcmi_insert(mcmi_insert[NINSERTS_CUMSUM[c] +: NINSERTS[c]]),
                     .mcmi_write(mcmi_write[NWRITES_CUMSUM[c] +: NWRITES[c]]),
                     .mcmi_bypass(mcmi_bypass[NBYPASSES_CUMSUM[c] +: NBYPASSES[c]]),
                     .mcmi_ifetch_req(mcmi_ifetch_req[NIFETCHES_CUMSUM[c] +: NIFETCHES[c]]),
                     .mcmi_ifetch_resp(mcmi_ifetch_resp[NIFETCHES_CUMSUM[c] +: NIFETCHES[c]]),
                     .mcmi_ievict(mcmi_ievict[NIEVICTS_CUMSUM[c] +: NIEVICTS[c]]),
                     .mcmi_decode(mcmi_decode[NDECODES_CUMSUM[c] +: NDECODES[c]]),
                     .nmi_pend(nmi_pend[c]),
                     .interrupt_pend(interrupt_pend[c]),
                     .mtime(mtime),
                     .timeCsr(timeCsr[c]),
                     .MTIP(mtip_pend[c]),
                     .imsic_msi(imsic_msi[c]),
                     .debug_mode(debug_mode[c]),
                     .haltreq(DM_DebugReq_Valids[c]),
                     .terminate(cosim_terminate[c]),
                     .eot_addr(eot_addr),
                     .addr_map(addr_map),
                     .poke_event_out(poke_event_out[c]),
                     .poke_event_in(poke_event_in),
                     .cycles_since_retire(cycles_since_retire[c]),
                     .disable_checks(disable_checks),
                     .cvm_done(cvm_done),
                     .boot_done(boot_done[c]),
 `ifdef CACHE_MODEL_EN
                     .devict_cl_valid(devict_cl_valid[c]),
                     .devict_cl_addr(devict_cl_addr[c]),
                     .flush_cl_valid(flush_cl_valid[c]),
                     .flush_cl_addr(flush_cl_addr[c]),
                     // Writebacks and dfetches carry no hart, so only cosim instance 0 gets them.
                     .writeback_cl_valid(c == 0 ? writeback_cl_valid : 2'b00),
                     .writeback_cl_addr(writeback_cl_addr),
                     .writeback_cl_data(writeback_cl_data),
                     .writeback_cl_mask(writeback_cl_mask),
                     .writeback_cl_retained(writeback_cl_retained),
                     .dfetch_cl_valid(c == 0 ? dfetch_cl_valid : 2'b00),
                     .dfetch_cl_addr(dfetch_cl_addr),
 `else
                     .devict_cl_valid(),
                     .devict_cl_addr(devict_addr),
                     .flush_cl_valid('0),
                     .flush_cl_addr('0),
                     .writeback_cl_valid('0),
                     .writeback_cl_addr(writeback_addr),
                     .writeback_cl_data(writeback_data),
                     .writeback_cl_mask(writeback_mask),
                     .writeback_cl_retained('0),
                     .dfetch_cl_valid('0),
                     .dfetch_cl_addr(dfetch_addr),
                     // Tying to 0 to prevent X-propagation
 `endif


                     `RV_TESTER_TRANSACTIONS_COSIM_SOURCE_PORTS(1, c, 0)
                     );
  end

  assign boot_done_all = &boot_done;
`else
  // No cosim drives boot_done, so treat boot as done. Without this the
  // interrupt tick generators see an undriven boot_done.
  assign boot_done = '1;
  assign boot_done_all = '1;
`endif

  always @(posedge dut_clk[TB_CLK_IDX]) begin
    if (eot_status != 0)
      /* verilator lint_off ASSIGNIN */
      cosim_eot_addr <= eot_addr;
    /* verilator lint_on ASSIGNIN */
  end

  // MTI injection (random/uarch) from the interrupts block; kept internal and
  // OR'd with the sysmod-ACLINT compare to form the MTIP driven to the DUT.
  logic mti [NHARTS-1:0];
  for (genvar c = 0; c < NHARTS; c++) begin: gen_mtip_or
    assign mtip[c] = mti[c] | interrupt[c].mti;
  end

  for (genvar c = 0; c < NHARTS; c++) begin: interrupts
    interrupts #(
                 .NUM(c),
                 `TOPOLOGY_CFG,
                 `RV_TESTER_TRANSACTIONS_INTERRUPTS_SOURCE_PARAMS(0)
                 ) interrupts (
                               .clk(dut_clk[AXI_CLK_IDX]),
                               .sys_reset(sys_reset[AXI_CLK_IDX]),
                               .reset(dut_reset[AXI_CLK_IDX]),
                               .boot_done(boot_done[c]),
                               .nmi(nmi[c].nmi),
                               .mti(mti[c]),
                               `RV_TESTER_TRANSACTIONS_INTERRUPTS_SOURCE_PORTS(2,c,0)
                               );
  end

  for (genvar c = 0; c < NHARTS; c++) begin: triggers
    triggers #(
               .NUM(c),
               `TOPOLOGY_CFG,
               `RV_TESTER_TRANSACTIONS_TRIGGERS_SOURCE_PARAMS(0)
               ) triggers (
                           .tb_clk(dut_clk[TB_CLK_IDX]),
                           .clk(dut_clk[AXI_CLK_IDX]),
                           .reset(dut_reset[AXI_CLK_IDX]),
                           .event_trigger_vec(event_triggers),
                           `RV_TESTER_TRANSACTIONS_TRIGGERS_SOURCE_PORTS(2,c,0)
                           );
  end

  always_comb begin
    cosim_terminate_any = '0;
    for (int i=0; i<NHARTS; i++) begin
      cosim_terminate_any |= cosim_terminate[i].terminate;
    end
  end

`ifdef RV_TESTER_PMCI_ENABLE
  if (PMU_ENABLE) begin : pmu_en
    for (genvar p = 0; p < NHARTS; p++) begin: pmu_inst
      if (p == 0 && SC_PMCI_EN) begin : pmu_c0
        pmu #(
              .NUM(p),
              .NRET(NRETS[p]),
              .SC_PMCI_ENABLED(1'b1),
              `TOPOLOGY_CFG,
              `RV_TESTER_TRANSACTIONS_PMU_CORE_SOURCE_PARAMS(0),
              `RV_TESTER_TRANSACTIONS_PMU_SC_SOURCE_PARAMS(0)
              ) pmu (
                     .clk(dut_clk[CORE_CLK_IDX]),
                     .sys_reset(sys_reset[CORE_CLK_IDX]),
                     .reset(dut_reset[CORE_CLK_IDX]),
                     .clocks,
                     .pmci(pmci[p]),
                     .hpmi(hpmi[p]),
                     .sc_pmci(sc_pmci),
                     .rvfi(rvfi[NRETS_CUMSUM[p] +: NRETS[p]]),
                     .terminate(terminate_sync[CORE_CLK_IDX]),
                     `RV_TESTER_TRANSACTIONS_PMU_CORE_SOURCE_PORTS(1, p, 0),
                     `RV_TESTER_TRANSACTIONS_PMU_SC_SOURCE_PORTS(1, p, 0)
                     );
      end else begin : pmu_cX
        pmu #(
              .NUM(p),
              .NRET(NRETS[p]),
              .SC_PMCI_ENABLED(1'b0),
              `TOPOLOGY_CFG,
              `RV_TESTER_TRANSACTIONS_PMU_CORE_SOURCE_PARAMS(0)
              ) pmu (
                     .clk(dut_clk[CORE_CLK_IDX]),
                     .sys_reset(sys_reset[CORE_CLK_IDX]),
                     .reset(dut_reset[CORE_CLK_IDX]),
                     .clocks,
                     .pmci(pmci[p]),
                     .hpmi(hpmi[p]),
                     .sc_pmci(),
                     .rvfi(rvfi[NRETS_CUMSUM[p] +: NRETS[p]]),
                     .terminate(terminate_sync[CORE_CLK_IDX]),
                     `RV_TESTER_TRANSACTIONS_PMU_CORE_SOURCE_PORTS(1, p, 0)
                     );
      end
    end
  end
`endif

  assign tx_dom_1.logger_cycle_0s[0][0].valid = gen_clocks;
  assign tx_dom_1.logger_cycle_0s[0][0].data.location = location;
  assign tx_dom_1.logger_cycle_0s[0][0].data.clock = clocks;

  assign tx_dom_1.logger_timestamp_0s[0][0].valid = gen_timestamp && (current_time != 0);
  assign tx_dom_1.logger_timestamp_0s[0][0].data.location = location;
  assign tx_dom_1.logger_timestamp_0s[0][0].data.timeval = current_time;

  // Generated AXI interface instantiations from topology
  `AXI_INSTANTIATION

    localparam int unsigned XbarAddrWidth = topology.TOP.PLATFORM.AXI_SW[AXI_IDX].ADDR_WIDTH;
  function automatic void rv_tester_set_address_map(int unsigned i, longint unsigned start_addr, longint unsigned end_addr, int unsigned device);
    addr_map[i] = '{
                    idx       : device                       ,
                    start_addr: XbarAddrWidth'(start_addr)   ,
                    end_addr  : XbarAddrWidth'(end_addr  )
                    };

  endfunction
  export "DPI-C" function rv_tester_set_address_map;

  // Read-only accessor for the TB cycle counter. Called from C++ (EAM) only on
  // exclusive (locked) AXI transactions, so it costs nothing per clock.
  function automatic longint unsigned rv_tester_get_clocks();
    return clocks;
  endfunction
  export "DPI-C" function rv_tester_get_clocks;

  always @(posedge dut_clk[TB_CLK_IDX]) begin
    assertion_test_cycle_check: assert(assertion_test_cycle == '0 || clocks != 64'(assertion_test_cycle)) else $error("assertion test");
  end

  always @(posedge dut_clk[TB_CLK_IDX]) begin
    if (!rv_tester_reset) begin
      terminate_never_unknown: assert(!$isunknown(terminate))
        else $error("Error: <%0d> %m: terminate is X/Z (terminate=%b)", clocks, terminate);
    end
  end

endmodule
