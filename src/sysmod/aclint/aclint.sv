// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

// ACLINT timer model, SV side; aclint.cpp owns the MMRs and drives this module
// over DPI through the scope registered for its topology location.
// mtime advances by the tick increment per reference edge; mtip is
// mtime >= mtimecmp per hart.
// aclint_time_sync is the commit strobe of a two-phase time sync, armed from C++.
// aclint_ctime_wr/_data report each model CTIME write to the checkers.
module aclint_model #(
    parameter int NHARTS = 1,
    parameter int NUM    = 0
  ) (
    input  logic              clk,
    input  logic              reset,
    input  logic              aclint_ref_clk,
    input  logic              aclint_ref_reset,
    output logic              aclint_ref_pulse,
    output logic              aclint_time_sync,
    output logic              aclint_ctime_wr,
    output logic [63:0]       aclint_ctime_wr_data,
    output logic [63:0]       mtime,
    output logic [NHARTS-1:0] mtip
  );

  parameter int unsigned location = cvm_topology_gen::get_location (cvm_topology_gen::mods.TOP.PLATFORM.SYSMOD.ACLINT.ID, NUM);

  `CVM_REGISTRY_SET_SCOPE(location)

  // No timer interrupt until software programs a compare; mirrored in aclint.h.
  localparam logic [63:0] MTIMECMP_RESET = 64'hFFFFFFFF_FFFFFFFF;

  // Mirrors DEFAULT_TICK_INCR in aclint.h until the C++ side selects another.
  logic [7:0] tick_incr_dpi = 8'd10;

  function void aclint_set_tick_incr (byte unsigned tick_incr);
    tick_incr_dpi = tick_incr;
  endfunction
  export "DPI-C" function aclint_set_tick_incr;

  logic [63:0] mtime_q              = '0;
  logic [63:0] mtime_dpi            = '0;
  int unsigned mtime_wr_req         = 0;
  int unsigned mtime_wr_ack         = 0;
  logic [63:0] mtimecmp [NHARTS-1:0] = '{default: MTIMECMP_RESET};

  // A staged SW write is visible at once: the broadcast that follows carries the written value.
  assign mtime = (mtime_wr_req != mtime_wr_ack) ? mtime_dpi : mtime_q;

  // Per-register req/ack staging keeps one non-blocking driver on mtimecmp and
  // keeps writes to distinct registers within one reference period apart.
  logic [63:0] mtimecmp_dpi     [NHARTS-1:0] = '{default: MTIMECMP_RESET};
  int unsigned mtimecmp_wr_req  [NHARTS-1:0] = '{default: 0};
  int unsigned mtimecmp_wr_ack  [NHARTS-1:0] = '{default: 0};

  // A compare of a hart this testbench does not populate raises no interrupt.
  function void aclint_set_mtimecmp (int unsigned hartid, longint unsigned val);
    if (int'(hartid) < NHARTS) begin
      mtimecmp_dpi[hartid] = val;
      mtimecmp_wr_req[hartid]++;
    end
  endfunction
  export "DPI-C" function aclint_set_mtimecmp;

  function void aclint_set_mtime (longint unsigned val);
    mtime_dpi = val;
    mtime_wr_req++;
  endfunction
  export "DPI-C" function aclint_set_mtime;

  function longint unsigned aclint_get_mtime ();
    return (mtime_wr_req != mtime_wr_ack) ? mtime_dpi : mtime_q;
  endfunction
  export "DPI-C" function aclint_get_mtime;

  // Commit mtime armed by the C++ side; the strobe fires in the reference domain.
  int unsigned sync_req        = 0;
  int unsigned sync_ack        = 0;
  logic [63:0] sync_commit_dpi = '0;
  logic [63:0] sync_commit_q   = '0;
  logic [63:0] sync_target_q   = '0;
  logic        sync_armed      = 1'b0;
  int unsigned sync_fire_req   = 0;
  int unsigned sync_fire_ack   = 0;
  int unsigned sync_pulse_cnt  = 0;
  int unsigned sync_stage_cnt  = 0;
  // Staging delay in reference cycles and strobe width in clk cycles, given per sync.
  int unsigned sync_stage_dpi  = 0;
  int unsigned sync_strobe_dpi = 1;

  function void aclint_sync_start (longint unsigned commit_mtime, int unsigned stage_ref_cycles, int unsigned strobe_cycles);
    sync_commit_dpi = commit_mtime;
    sync_stage_dpi  = stage_ref_cycles;
    sync_strobe_dpi = strobe_cycles;
    sync_req++;
  endfunction
  export "DPI-C" function aclint_sync_start;

  function int aclint_sync_active ();
    return ((sync_req != sync_ack) || sync_armed || (sync_fire_req != sync_fire_ack) || (sync_pulse_cnt != 0)) ? 1 : 0;
  endfunction
  export "DPI-C" function aclint_sync_active;

  // One clk pulse per issued CTIME write, for the checkers.
  int unsigned ctime_wr_req = 0;
  int unsigned ctime_wr_ack = 0;
  logic        aclint_ctime_wr_q = '0;
  logic [63:0] ctime_wr_data_dpi = '0;
  logic [63:0] aclint_ctime_wr_data_q = '0;
  assign aclint_ctime_wr      = aclint_ctime_wr_q;
  assign aclint_ctime_wr_data = aclint_ctime_wr_data_q;

  function void aclint_note_ctime_wr (longint unsigned value);
    ctime_wr_data_dpi = value;
    ctime_wr_req++;
  endfunction
  export "DPI-C" function aclint_note_ctime_wr;

  // Commit strobe start, reported with the staged target.
  import "DPI-C" context function void aclint_sync_pulse (longint unsigned mtime, longint unsigned target);

  // Staged SW writes commit here so mtime_q keeps a single synchronous driver;
  // the req/ack hand-off avoids mixing blocking and non-blocking assignments (BLKANDNBLK).
  always @(posedge aclint_ref_clk) begin
    if (aclint_ref_reset) begin
      mtime_q      <= '0;
      mtime_wr_ack <= mtime_wr_req;
    end else if (mtime_wr_req != mtime_wr_ack) begin
      mtime_q      <= mtime_dpi;
      mtime_wr_ack <= mtime_wr_req;
    end else begin
      mtime_q <= mtime_q + 64'(tick_incr_dpi);
    end
  end

  always @(posedge aclint_ref_clk) begin
    for (int i = 0; i < NHARTS; i++) begin
      if (aclint_ref_reset) begin
        mtimecmp[i]        <= MTIMECMP_RESET;
        mtimecmp_wr_ack[i] <= mtimecmp_wr_req[i];
      end else if (mtimecmp_wr_req[i] != mtimecmp_wr_ack[i]) begin
        mtimecmp[i]        <= mtimecmp_dpi[i];
        mtimecmp_wr_ack[i] <= mtimecmp_wr_req[i];
      end
    end
  end

  // Commit strobe sequencer: the staging delay gives the CTIME writes time to
  // leave the model before the commit value is compared against mtime.
  always @(posedge aclint_ref_clk) begin
    if (aclint_ref_reset) begin
      sync_armed     <= 1'b0;
      sync_stage_cnt <= 0;
      sync_ack       <= sync_req;
    end else if (sync_req != sync_ack) begin
      sync_armed     <= 1'b1;
      sync_stage_cnt <= sync_stage_dpi;
      sync_commit_q  <= sync_commit_dpi;
      sync_target_q  <= ctime_wr_data_dpi;
      sync_ack       <= sync_req;
    end else if (sync_armed && (sync_stage_cnt != 0)) begin
      sync_stage_cnt <= sync_stage_cnt - 1;
    end else if (sync_armed && (mtime_q >= sync_commit_q)) begin
      sync_armed    <= 1'b0;
      sync_fire_req <= sync_fire_req + 1;
      aclint_sync_pulse(mtime_q, sync_target_q);
    end
  end

  always @(posedge clk) begin
    if (reset) begin
      sync_pulse_cnt <= 0;
      sync_fire_ack  <= sync_fire_req;
    end else if (sync_fire_req != sync_fire_ack) begin
      sync_pulse_cnt <= sync_strobe_dpi;
      sync_fire_ack  <= sync_fire_req;
    end else if (sync_pulse_cnt != 0) begin
      sync_pulse_cnt <= sync_pulse_cnt - 1;
    end
  end
  assign aclint_time_sync = (sync_pulse_cnt != 0);

  // One strobe per reference edge, detected in the model clk domain, for a DUT
  // that takes the reference tick as a pulse synchronous to that domain.
  logic [1:0] ref_clk_sync = '0;
  always @(posedge clk) begin
    if (reset) ref_clk_sync <= '0;
    else       ref_clk_sync <= {ref_clk_sync[0], aclint_ref_clk};
  end
  assign aclint_ref_pulse = ref_clk_sync[0] & ~ref_clk_sync[1];

  for (genvar h = 0; h < NHARTS; h++) begin : gen_mtip
    assign mtip[h] = (mtime_q >= mtimecmp[h]);
  end

  always @(posedge clk) begin
    if (reset) begin
      aclint_ctime_wr_q <= '0;
      ctime_wr_ack      <= ctime_wr_req;
    end else begin
      aclint_ctime_wr_q <= (ctime_wr_req != ctime_wr_ack);
      if (ctime_wr_req != ctime_wr_ack) aclint_ctime_wr_data_q <= ctime_wr_data_dpi;
      ctime_wr_ack      <= ctime_wr_req;
    end
  end
endmodule
