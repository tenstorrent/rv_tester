// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

module rv_tester_clkgen #(
                          parameter int CLOCK_FREQ_MHZ = 2000,
                          // rvt_lint: waive unused-parameter -- read by the Palladium clock generator
                          parameter int FASTEST_FREQ_MHZ = 2000
                          ) (
                             input logic fastest_clk,
                             output logic clk
                             );

  localparam int CLOCK_PERIOD_PS = CLOCK_FREQ_MHZ == 0 ? 0 : 1000000 / CLOCK_FREQ_MHZ;

  if (CLOCK_FREQ_MHZ == 0) begin : g_clock_freq_check
    $error("Error: %m: CLOCK_FREQ_MHZ is 0; pass the clock frequency table to rv_tester through CLK_PROFILE_FREQ_MHZ");
  end

`ifndef PALLADIUM_CAKE1X
  logic unused_fastest_clk_ok;
  assign unused_fastest_clk_ok = fastest_clk;
`endif

`ifdef IXCOM_COMPILE
 `ifdef PALLADIUM_CAKE1X
  IXCcake1x #(.FREQ(CLOCK_FREQ_MHZ),.BFREQ(FASTEST_FREQ_MHZ)) uclk (.clkBase(fastest_clk),.clkOut(clk));
 `else
  IXCclkgen #(CLOCK_PERIOD_PS/2) uclk (clk);
 `endif
`else
 `ifdef ZEBU_CLOCK_DELAY_PORT
  clockDelayPort #(CLOCK_PERIOD_PS/2,CLOCK_PERIOD_PS/2,0) ClockPort(clk);
 `else
     logic c = '0;
     initial forever  #(CLOCK_PERIOD_PS*1ps/2) c = ~c;
     assign clk = c;
 `endif
`endif

endmodule
