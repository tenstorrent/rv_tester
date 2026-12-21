// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

module triggers
  import rv_tester_params::*;
  #(
    parameter int NUM = -1,
    `TOPOLOGY,
    `RV_TESTER_TRANSACTIONS_TRIGGERS_OUTPUT_PARAMS
    )
  (
   input logic tb_clk,
   input logic clk,
   input logic reset,
   input event_trigger_intf_t event_trigger_vec [NHARTS-1:0],
   `RV_TESTER_TRANSACTIONS_TRIGGERS_OUTPUT_PORTS
   );

  import "DPI-C" function int unsigned get_random_in_range(int unsigned min, int unsigned max);

  logic [int'(TRIGGER_COUNT)-1:0] hart_specific_event_trigger;
  logic [NHARTS-1:0] event_trigger_vlds;
  logic [NHARTS-1:0] event_trigger_vlds_latched;
  
  for (genvar i = 0; i < int'(TRIGGER_COUNT); i++) begin : g_hart_trigger
    assign hart_specific_event_trigger[i] = event_trigger_vec[NUM][i].valid;
  end

  always_comb begin
    for (int unsigned hart_num = 0; hart_num < NHARTS; hart_num++) begin
      event_trigger_vlds[hart_num] = 1'b0;
      for (int trigger_num = 0; trigger_num < TRIGGER_COUNT; trigger_num++) begin
        event_trigger_vlds[hart_num] |= event_trigger_vec[hart_num][trigger_num].valid;
      end
    end
  end
  localparam int unsigned LOCATION = cvm_topology_gen::get_location (cvm_topology_gen::mods.TOP.PLATFORM.TRIGGERS.ID, NUM);

  `CVM_REGISTRY_SET_SCOPE(LOCATION)

  // -------------------------
  // SV->C++ Messages/Packets
  // -------------------------
  logic reset_d1;
  int unsigned tb_clocks = 0;
  int unsigned interrupt_injection_count;
  int unsigned interrupt_injection_initial_delay;
  int unsigned interrupt_injection_rand_delay_min;
  int unsigned interrupt_injection_rand_delay_max;
  always @(posedge tb_clk) begin
    tb_clocks <= tb_clocks + 1;
    reset_d1 <= reset;
    if (~reset & reset_d1) begin
      interrupt_injection_count <= unsigned'(cvm_plusargs::get_int("interrupt_injection_count"));
      interrupt_injection_initial_delay <= cvm_rand::get("interrupt_injection_initial_delay");
      interrupt_injection_rand_delay_min <= unsigned'(cvm_plusargs::get_int("interrupt_injection_rand_delay_min"));
      interrupt_injection_rand_delay_max <= unsigned'(cvm_plusargs::get_int("interrupt_injection_rand_delay_max"));
    end
  end

  bit trigger_interrupt = 1'b0;
  bit trigger_interrupt_delayed = 1'b0;
  int unsigned clocks = 0;
  int unsigned cur_interrupt_count = 0;
  int unsigned next_interrupt_clock = 0;
  bit interrupt_sequence_active = 1'b0;

  // Next-state values: an INTERRUPT event reloads the count and the first
  // fire time in the same cycle it is seen.
  int unsigned cur_interrupt_count_next;
  int unsigned next_interrupt_clock_next;
  logic        fire_interrupt;
  always_comb begin
    cur_interrupt_count_next  = cur_interrupt_count;
    next_interrupt_clock_next = next_interrupt_clock;
    if (hart_specific_event_trigger[INTERRUPT]) begin
      cur_interrupt_count_next  = interrupt_injection_count;
      next_interrupt_clock_next = clocks + interrupt_injection_initial_delay;
    end
    fire_interrupt = !reset && (cur_interrupt_count_next > 0) && (clocks == next_interrupt_clock_next);
  end

  always @(posedge clk) begin
    clocks <= clocks + 1;
    trigger_interrupt <= fire_interrupt;
    trigger_interrupt_delayed <= trigger_interrupt;
    if (fire_interrupt) begin
      cur_interrupt_count <= cur_interrupt_count_next - 1;
      // DPI call stays in the clocked block so the random stream advances
      // only when an interrupt fires.
      next_interrupt_clock <= clocks + get_random_in_range(interrupt_injection_rand_delay_min, interrupt_injection_rand_delay_max);
    end else begin
      cur_interrupt_count <= cur_interrupt_count_next;
      next_interrupt_clock <= next_interrupt_clock_next;
    end
    if (reset || (cur_interrupt_count_next == 0)) begin
      event_trigger_vlds_latched <= '0;
      interrupt_sequence_active <= 1'b0;
    end else if (hart_specific_event_trigger[INTERRUPT]) begin
      event_trigger_vlds_latched <= event_trigger_vlds;
      interrupt_sequence_active <= 1'b1;
    end
  end

  // m_event_trigger_ticks
  assign m_event_trigger_ticks[0].valid = trigger_interrupt & (LOCATION != cvm_topology::nil);
  assign m_event_trigger_ticks[0].data.location = LOCATION;
  // Use latched value when interrupt sequence is active, otherwise use current value
  assign m_event_trigger_ticks[0].data.per_core_evt_vector = {{(32 - NHARTS){1'b0}}, 
                                                              interrupt_sequence_active ? event_trigger_vlds_latched : event_trigger_vlds};
  assign m_event_trigger_ticks[0].data.event_trigger = $bits(m_event_trigger_ticks[0].data.event_trigger)'(hart_specific_event_trigger);
  assign m_event_trigger_delayed_ticks[0].valid = trigger_interrupt_delayed & (LOCATION != cvm_topology::nil);
  assign m_event_trigger_delayed_ticks[0].data.location = LOCATION;

endmodule
