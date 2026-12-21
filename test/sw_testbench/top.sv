// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

module top
    import rv_tester_params::*;
(
    input clk_ext [NCLKS-1:0]
);

    typedef enum int {
      SW_1C,
      SW_2C,
      SW_8C,
      SW_16C
    } harness_id;
 
    localparam harness_id HARNESS = `HARNESS;
    
    `RV_TESTER_VARS(cvm_topology_gen::mods)

    function automatic bit [NCLKS-1:0][31:0] clk_set(int unsigned tb, int unsigned core, int unsigned axi,
                                                     int unsigned soc, int unsigned ref_clk);
        bit [NCLKS-1:0][31:0] freq_mhz = '0;
        freq_mhz[TB_CLK_IDX]   = tb;
        freq_mhz[CORE_CLK_IDX] = core;
        freq_mhz[AXI_CLK_IDX]  = axi;
        freq_mhz[SOC_CLK_IDX]  = soc;
        freq_mhz[REF_CLK_IDX]  = ref_clk;
        return freq_mhz;
    endfunction

    localparam bit [NCLKS-1:0][31:0] CLOCK_FREQ_MHZ = clk_set(2000, 2000, 1000, 500, 100);

    localparam CLK_PROFILE_FREQ_MHZ = {
        clk_set(2100,  700, 2100, 2100, 2100),
        clk_set(2100, 2100, 2100, 2100, 2100),
        clk_set(2100, 2100, 2100, 2100, 2100),
        clk_set(2100, 2100, 2100, 2100, 2100),
        clk_set(2100, 2100, 2100, 2100, 2100),
        clk_set(1500, 1500, 1500, 1500, 1500),
        CLOCK_FREQ_MHZ
    };

    rv_tester #(
        .CLK_PROFILE_FREQ_MHZ(CLK_PROFILE_FREQ_MHZ),
        .GLITCH_FREE_CLK_SWITCH(HARNESS != SW_2C),
        .TOPOLOGY(cvm_topology_gen::topology_t),
        .topology(cvm_topology_gen::mods)
    ) tester (
        // rvt_lint: waive wildcard_port_conn -- the harness connects the RV_TESTER_VARS bundle by name
        .*
    );

    assign dut_clk = clk;

    // Every clock, TB_CLK and REF_CLK included, must run at the selected
    // profile's frequency once cold reset is released. Under +dyn_clk_switch a
    // clock may only be off for a few edges after a switch that changed its own
    // frequency.
    localparam int unsigned NUM_CLK_TABLE_ROWS = $bits(CLK_PROFILE_FREQ_MHZ) / (int'(NCLKS) * 32);
    typedef bit [NUM_CLK_TABLE_ROWS-1:0][NCLKS-1:0][31:0] clk_freq_table_t;
    localparam clk_freq_table_t CLK_FREQ_TABLE = clk_freq_table_t'(CLK_PROFILE_FREQ_MHZ);
    localparam int unsigned CLK_SETTLE_EDGES = 4;
    int check_clk_profile = 0;
    bit check_dyn_clk_switch = '0;
    initial begin
        void'($value$plusargs("clk_profile=%d", check_clk_profile));
        if (check_clk_profile < 0 || check_clk_profile >= int'(NUM_CLK_TABLE_ROWS)) check_clk_profile = 0;
        check_dyn_clk_switch = $test$plusargs("dyn_clk_switch");
    end

    function automatic realtime expected_clk_period(int mode, int clk_idx);
        foreach (CLK_FREQ_TABLE[m, c]) begin
            if (m == mode && c == clk_idx) return 1000000.0 / real'(CLK_FREQ_TABLE[m][c]) * 1ps;
        end
        return 0;
    endfunction

    for (genvar c = 0; c < NCLKS; c++) begin : g_clk_freq_check
        realtime last_edge = 0;
        int last_mode = -1;
        int unsigned settle_edges = 0;
        // rvt_lint: waive-start blocking_in_seq -- checker state is private to this block and read back in the same evaluation
        always @(posedge clk[c]) begin
            automatic int mode = check_dyn_clk_switch ? int'(tester.clock_mode) : check_clk_profile;
            automatic realtime expected = expected_clk_period(mode, c);
            if (last_mode >= 0 && expected != expected_clk_period(last_mode, c)) begin
                settle_edges = CLK_SETTLE_EDGES;
            end
            if (last_edge != 0) begin
                automatic realtime period = $realtime - last_edge;
                if (period <= expected + 2ps && period >= expected - 2ps) begin
                    settle_edges = 0;
                end else if (settle_edges != 0) begin
                    settle_edges--;
                end else if (!reset[COLD_RESET_IDX]) begin
                    $error("clk[%0d] period %0.1f ps, expected %0.1f ps for clock mode %0d",
                           c, period / 1ps, expected / 1ps, mode);
                end
            end
            last_mode = mode;
            last_edge = $realtime;
        end
        // rvt_lint: waive-stop blocking_in_seq
    end

    // Under +dyn_clk_switch every switch must follow +dyn_clk_switch_profile and land
    // +freq_switch_ncycles TB cycles after the previous one.
    // The reset-time load of +clk_profile settles before switches are checked.
    localparam int NUM_SWITCH_PROFILES = int'(NUM_CLK_TABLE_ROWS) - 1;
    int check_switch_profile = 0;
    longint unsigned check_switch_ncycles = 0;
    initial begin
        void'($value$plusargs("dyn_clk_switch_profile=%d", check_switch_profile));
        void'($value$plusargs("freq_switch_ncycles=%d", check_switch_ncycles));
    end

    int unsigned switch_settle_edges = 0;
    int last_switch_mode = 0;
    longint unsigned last_switch_clock = 0;
    int unsigned num_switches = 0;
    int unsigned num_unordered_switches = 0;
    // rvt_lint: waive-start blocking_in_seq -- checker state is private to this block and read back in the same evaluation
    always @(posedge clk[TB_CLK_IDX]) begin
        automatic int mode = int'(tester.clock_mode);
        automatic int ascending = (last_switch_mode == NUM_SWITCH_PROFILES) ? 1 : last_switch_mode + 1;
        automatic int descending = (last_switch_mode <= 1) ? NUM_SWITCH_PROFILES : last_switch_mode - 1;
        automatic longint unsigned gap = tester.clocks - last_switch_clock;
        if (!check_dyn_clk_switch || tester.rv_tester_reset || tester.rv_tester_reset_d1) begin
            switch_settle_edges = 2;
        end else if (switch_settle_edges != 0) begin
            switch_settle_edges--;
        end else if (mode != last_switch_mode) begin
            if (check_switch_profile == 1 && (mode < 1 || mode > NUM_SWITCH_PROFILES || mode == last_switch_mode)) begin
                $error("random clock switch %0d -> %0d, expected another profile in 1..%0d", last_switch_mode, mode, NUM_SWITCH_PROFILES);
            end
            if (check_switch_profile == 2 && mode != descending) begin
                $error("descending clock switch %0d -> %0d, expected %0d", last_switch_mode, mode, descending);
            end
            if (check_switch_profile == 0 && mode != ascending) begin
                $error("ascending clock switch %0d -> %0d, expected %0d", last_switch_mode, mode, ascending);
            end
            if (mode != ascending) num_unordered_switches++;
            if (num_switches != 0 && check_switch_ncycles != 0 && gap != check_switch_ncycles) begin
                $error("clock switch %0d -> %0d came %0d TB cycles after the previous one, expected %0d",
                       last_switch_mode, mode, gap, check_switch_ncycles);
            end
            num_switches++;
            last_switch_clock = tester.clocks;
        end
        last_switch_mode = mode;
    end
    // rvt_lint: waive-stop blocking_in_seq

    // With five other profiles to pick from, four random switches all land in ascending order with probability (1/5)^4
    final begin
        if (check_dyn_clk_switch && check_switch_profile == 1 && num_switches >= 4 && num_unordered_switches == 0) begin
            $error("%0d random clock switches all followed ascending order", num_switches);
        end
    end

    /* verilator lint_off WIDTHEXPAND */
    assign core_no_fetch[cvm_topology_gen::mods.TOP.PLATFORM.NHARTS-1:0] = {cvm_topology_gen::mods.TOP.PLATFORM.NHARTS{reset[COLD_RESET_IDX] || reset[WARM_RESET_IDX]}};
    /* verilator lint_on WIDTHEXPAND */

    // TB-model reset per clock domain; same policy as the cluster harness.
    assign dut_reset[TB_CLK_IDX]   = reset[COLD_RESET_IDX] || reset[WARM_RESET_IDX];
    assign dut_reset[CORE_CLK_IDX] = &core_no_fetch || reset[WARM_RESET_IDX] || warm_reset_pullup;
    assign dut_reset[AXI_CLK_IDX]  = reset_window || reset[WARM_RESET_IDX] || warm_reset_pullup;
    assign dut_reset[SOC_CLK_IDX]  = reset[COLD_RESET_IDX];
    assign dut_reset[REF_CLK_IDX]  = reset_window;

    rv_tester_params::rvfi_t [rv_tester_params::TOTAL_NRETS-1:0] rvfi_next;

    function automatic void write_rvfi(byte unsigned valid, int unsigned rvfi_order, int unsigned hartid, int unsigned nretid, int unsigned insn, longint unsigned pc,
                                       byte unsigned rd_addr, longint unsigned rd_wdata);
        int unsigned idx = cvm_topology_gen::mods.TOP.PLATFORM.COSIM.RVFI.NRETS_CUMSUM[hartid] + nretid;
        rvfi_next[idx].valid = (valid != '0);
        rvfi_next[idx].order = {32'h0, rvfi_order};
        rvfi_next[idx].hart = hartid[HARTLEN-1:0];
        rvfi_next[idx].pc_rdata = pc;
        rvfi_next[idx].insn = insn;
        rvfi_next[idx].uop = {32'h0, insn};
        rvfi_next[idx].mode = 4'h3;
        rvfi_next[idx].last_uop = '1;
        rvfi_next[idx].rd_addr = rd_addr[5:0];
        rvfi_next[idx].rd_wdata = rd_wdata;
        rvfi_next[idx].trap = '0;
        rvfi_next[idx].cause = '0;
        rvfi_next[idx].mem_rmask = '0;
        rvfi_next[idx].mem_wmask = '0;
        rvfi_next[idx].mem_pa_valid = '1;
    endfunction

    function automatic void write_rvfi_store(int unsigned hartid, longint unsigned paddr, byte unsigned wmask,
                                             longint unsigned wdata, int unsigned attr);
        int unsigned idx = cvm_topology_gen::mods.TOP.PLATFORM.COSIM.RVFI.NRETS_CUMSUM[hartid];
        rvfi_next[idx].mem_addr = paddr;
        rvfi_next[idx].mem_paddr = paddr[PALEN-1:0];
        rvfi_next[idx].mem_wmask = wmask;
        rvfi_next[idx].mem_wdata = wdata;
        rvfi_next[idx].mem_attr = attr;
    endfunction

    function automatic void write_rvfi_trap(int unsigned rvfi_order, int unsigned hartid, longint unsigned pc, longint unsigned cause);
        int unsigned idx = cvm_topology_gen::mods.TOP.PLATFORM.COSIM.RVFI.NRETS_CUMSUM[hartid];
        write_rvfi(1, rvfi_order, hartid, 0, 0, pc, 0, 0);
        rvfi_next[idx].trap = '1;
        rvfi_next[idx].cause = cause;
    endfunction

    rv_tester_params::msi_t imsic_msi_next [cvm_topology_gen::mods.TOP.PLATFORM.NHARTS-1:0];

    function automatic void write_msi(int unsigned hartid, byte unsigned valid, longint unsigned addr, int unsigned data);
        imsic_msi_next[hartid] = '0;
        imsic_msi_next[hartid].valid = (valid != '0);
        imsic_msi_next[hartid].addr = addr;
        imsic_msi_next[hartid].data = data;
    endfunction

    export "DPI-C" function write_rvfi;
    export "DPI-C" function write_rvfi_trap;
    export "DPI-C" function write_rvfi_store;
    export "DPI-C" function write_msi;

    import "DPI-C" context function void get_1c_stimulus(logic reset, int unsigned order);
    import "DPI-C" context function void get_2c_stimulus(logic reset, int unsigned order);
    import "DPI-C" context function void get_8c_stimulus(logic reset, int unsigned order);
    import "DPI-C" context function void get_16c_stimulus(logic reset, int unsigned order);

    int unsigned order = '0;
    assign quiesced = '1;
    assign dmi_poll_timeout_terminate = '0;
    int unsigned reset_deassert_cycle = 100;
    assign warm_reset_en = '0;
    assign num_resets = -1;
    assign target_num_resets = 0;
  `ifdef UVM_MACROS_SVH
    assign uvm_done = '1;
  `endif 

    for (genvar i = 0; i < cvm_topology_gen::mods.TOP.PLATFORM.NHARTS; i++) begin : g_debug_mode
      assign debug_mode[i] = '0;
    end

    always @(posedge clk[CORE_CLK_IDX]) begin
        order <= order + 1;
        if (order <= reset_deassert_cycle) begin
            cold_reset <= '1;
        end else begin
            cold_reset <= '0;
        end
        case(HARNESS)
        SW_1C:
          get_1c_stimulus(reset[COLD_RESET_IDX], order);
        SW_2C:
          get_2c_stimulus(reset[COLD_RESET_IDX], order);
        SW_8C:
          get_8c_stimulus(reset[COLD_RESET_IDX], order);
        SW_16C:
          get_16c_stimulus(reset[COLD_RESET_IDX], order);
        default:
            $error("No harness specified");
        endcase
        rvfi <= rvfi_next;
        imsic_msi <= imsic_msi_next;
    end

endmodule
