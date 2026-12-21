// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

// rvt_lint_test.py enables the rules named after "expect:" and requires each
// to be reported on exactly the lines that name it.

`define DECLARE_SPARE(name) logic name;

module leaf (
  input  logic       clk,
  input  logic [7:0] wide,
  input  logic       spare,                    // expect: unused-port
  output logic [3:0] narrow
);
  logic [3:0] held;
  always_ff @(posedge clk) held <= wide;       // expect: width-trunc
  always_comb begin
    if (wide[0]) narrow = held;                // expect: inferred-latch
  end
endmodule

module rules_top #(
  parameter int depth = 4,                     // expect: param_naming unused-parameter
  parameter int CamelDepth = 4,
  parameter type word_t = logic,
  parameter type Badtype = logic               // expect: param_naming
) (
  input  logic       clk,
  input  logic [CamelDepth-1:0] camel_in,      // expect: unused-port
  input  word_t      word_in,                  // expect: unused-port
  input  Badtype     bad_in,                   // expect: unused-port
  input  logic [3:0] data,
  input  logic [7:0] wide,
  input  logic       spare,
  output logic [3:0] leaf_out,
  output logic [3:0] racy_a,
  output logic [3:0] racy_b,
  output logic [3:0] racy_c,
  output logic [3:0] racy_d,
  output logic [3:0] local_ok,
  output logic       flag
);
  logic [15:0] bus;
  logic [3:0]  narrow;
  logic        floating;                       // expect: unassigned-variable
  logic        sink;                           // expect: unused-but-set-variable

  assign sink = floating;

  logic        unused_sink;
  assign unused_sink = floating;

  `DECLARE_SPARE(spare_wire)                   // expect: unused-variable

  function void exported_to_c();
  endfunction
  export "DPI-C" function exported_to_c;

  function void never_called();                // expect: unused-subroutine
  endfunction

  leaf u_leaf (
    .clk,
    .wide  (bus),                              // expect: port-width-trunc
    .spare (),                                 // expect: empty-input-connection
    .narrow(leaf_out)
  );

  leaf u_wild (.*);                            // expect: wildcard_port_conn

  always_ff @(posedge clk) racy_a = data;      // expect: blocking_in_seq

  always @(posedge clk) begin
    automatic logic [3:0] scratch;
    scratch = data;
    local_ok <= scratch;
  end

  always_comb flag <= !data;                   // expect: nonblocking_in_comb logical_not_multibit

  always_ff @(posedge clk) begin
    case (narrow)                              // expect: case-default
      4'd0: bus <= 16'd1;
    endcase
  end

  // rvt_lint: waive blocking_in_seq -- covers the next line
  always_ff @(posedge clk) racy_b = ~data;

  // rvt_lint: waive-start blocking_in_seq -- covers the block
  always_ff @(posedge clk) racy_c = data + 4'd1;
  // rvt_lint: waive-stop blocking_in_seq

  // rvt_lint: waive blocking_in_seq
  always_ff @(posedge clk) racy_d = data;      // expect: blocking_in_seq
endmodule
