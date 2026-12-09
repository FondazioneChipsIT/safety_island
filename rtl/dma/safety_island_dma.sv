// Copyright 2026 Fondazione Chips-IT.
// Solderpad Hardware License, Version 0.51, see LICENSE for details.
// SPDX-License-Identifier: SHL-0.51

`include "idma/typedef.svh"
`include "obi/typedef.svh"

/// iDMA of the safety island: register frontend (`reg32_2d`, OBI configuration port), transfer id
/// generator, 2D midend and `rw_obi` backend, with one OBI manager port for the reads and one for
/// the writes.
///
/// The midend splits a 2D transfer into one 1D transfer per row. A transfer with no rows or no
/// bytes is refused: it moves nothing and completes at once.
///
/// The iDMA throttles the responses with the OBI `rready`, which the OBI of the island does not
/// have. Each manager port goes through an `rready` converter, which absorbs the responses in a
/// FIFO and lets as many requests in flight as the FIFO can hold.
module safety_island_dma #(
  /// OBI configuration of the manager ports
  parameter obi_pkg::obi_cfg_t ObiCfg           = obi_pkg::ObiDefaultConfig,
  /// OBI types of the manager ports, without `rready`
  parameter type               obi_a_chan_t     = logic,
  parameter type               obi_r_chan_t     = logic,
  parameter type               obi_req_t        = logic,
  parameter type               obi_rsp_t        = logic,
  /// OBI types of the configuration port, without `rready`
  parameter type               cfg_obi_a_chan_t = logic,
  parameter type               cfg_obi_req_t    = logic,
  parameter type               cfg_obi_rsp_t    = logic
) (
  input  logic              clk_i,
  input  logic              rst_ni,
  input  logic              test_mode_i,

  /// Configuration registers
  input  cfg_obi_req_t      cfg_obi_req_i,
  output cfg_obi_rsp_t      cfg_obi_rsp_o,

  /// Manager ports: read (0) and write (1)
  output obi_req_t    [1:0] obi_req_o,
  input  obi_rsp_t    [1:0] obi_rsp_i
);

  localparam int unsigned TFLenWidth = 24;
  // Dimensions of a transfer: the first is the one of the backend, the second the rows
  localparam int unsigned NumDim = 2;
  // Requests in flight of the backend, and depth of the response FIFO of the converters
  localparam int unsigned NumAxInFlight = 2;

  `IDMA_TYPEDEF_FULL_REQ_T(idma_req_t,
                           logic[ObiCfg.IdWidth-1:0],
                           logic[ObiCfg.AddrWidth-1:0],
                           logic[TFLenWidth-1:0])
  `IDMA_TYPEDEF_FULL_RSP_T(idma_rsp_t, logic[ObiCfg.AddrWidth-1:0])
  // The frontend has 32-bit repetitions, the strides must have the width of the addresses
  `IDMA_TYPEDEF_FULL_ND_REQ_T(idma_nd_req_t, idma_req_t, logic[31:0], logic[ObiCfg.AddrWidth-1:0])

  // The meta channels of the backend carry the address channel of the OBI request
  typedef struct packed {
    obi_a_chan_t a_chan;
  } obi_read_meta_channel_t;

  typedef struct packed {
    obi_read_meta_channel_t obi;
  } read_meta_channel_t;

  typedef struct packed {
    obi_a_chan_t a_chan;
  } obi_write_meta_channel_t;

  typedef struct packed {
    obi_write_meta_channel_t obi;
  } write_meta_channel_t;

  // The iDMA drives and expects `rready`
  `OBI_TYPEDEF_REQ_T(dma_obi_req_t, obi_a_chan_t)
  `OBI_TYPEDEF_REQ_T(cfg_rdy_obi_req_t, cfg_obi_a_chan_t)

  // ---------------
  // Configuration
  // ---------------

  cfg_rdy_obi_req_t [0:0] cfg_req;
  cfg_obi_rsp_t     [0:0] cfg_rsp;

  // The responses are never throttled and the register block leaves the optional fields undriven
  always_comb begin : proc_cfg
    cfg_req[0].a               = cfg_obi_req_i.a;
    cfg_req[0].req             = cfg_obi_req_i.req;
    cfg_req[0].rready          = 1'b1;
    cfg_obi_rsp_o              = cfg_rsp[0];
    cfg_obi_rsp_o.r.r_optional = '0;
  end

  // ---------------
  // iDMA
  // ---------------

  // 2D transfer from the frontend, and the 1D transfers (rows) of the midend to the backend
  idma_nd_req_t nd_req;
  idma_req_t    backend_req;
  idma_rsp_t    backend_rsp;
  logic         nd_req_valid,
                nd_req_ready,
                nd_rsp_valid,
                backend_req_valid,
                backend_req_ready,
                backend_rsp_valid,
                backend_rsp_ready;

  idma_pkg::idma_busy_t backend_busy;
  logic                 midend_busy;

  logic [31:0] next_id, completed_id;

  dma_obi_req_t [1:0] backend_obi_req, internal_obi_req;
  obi_rsp_t     [1:0] internal_obi_rsp;

  idma_reg32_2d #(
    .DataWidth  ( ObiCfg.DataWidth  ),
    .ComputeOps ( '0                ),
    .obi_req_t  ( cfg_rdy_obi_req_t ),
    .obi_rsp_t  ( cfg_obi_rsp_t     ),
    .dma_req_t  ( idma_nd_req_t     )
  ) i_frontend (
    .clk_i,
    .rst_ni,
    .dma_ctrl_req_i ( cfg_req            ),
    .dma_ctrl_rsp_o ( cfg_rsp            ),
    .dma_req_o      ( nd_req             ),
    .req_valid_o    ( nd_req_valid       ),
    .req_ready_i    ( nd_req_ready       ),
    .next_id_i      ( next_id            ),
    .stream_idx_o   (),
    .done_id_i      ( completed_id       ),
    .busy_i         ( backend_busy       ),
    .midend_busy_i  ( midend_busy        )
  );

  // The backend answers a row of length 0 as a whole transfer: with several rows, the id of the
  // transfer would be retired once per row. A transfer of length 0 is therefore a single row.
  idma_nd_req_t midend_req;

  always_comb begin : proc_zero_length
    midend_req = nd_req;
    if (nd_req.burst_req.length == '0) begin
      midend_req.d_req[0].reps = 32'd1;
    end
  end

  // The midend takes the request until its last row is in the backend, and answers once, when
  // the last row is done
  idma_nd_midend #(
    .NumDim        ( NumDim                        ),
    .addr_t        ( logic[ObiCfg.AddrWidth-1:0]   ),
    .idma_req_t    ( idma_req_t                    ),
    .idma_rsp_t    ( idma_rsp_t                    ),
    .idma_nd_req_t ( idma_nd_req_t                 ),
    .RepWidths     ( '{default: 32'd32}            )
  ) i_midend (
    .clk_i,
    .rst_ni,
    .nd_req_i          ( midend_req        ),
    .nd_req_valid_i    ( nd_req_valid      ),
    .nd_req_ready_o    ( nd_req_ready      ),
    .nd_rsp_o          (),
    .nd_rsp_valid_o    ( nd_rsp_valid      ),
    .nd_rsp_ready_i    ( 1'b1              ),
    .burst_req_o       ( backend_req       ),
    .burst_req_valid_o ( backend_req_valid ),
    .burst_req_ready_i ( backend_req_ready ),
    .burst_rsp_i       ( backend_rsp       ),
    .burst_rsp_valid_i ( backend_rsp_valid ),
    .burst_rsp_ready_o ( backend_rsp_ready ),
    .busy_o            ( midend_busy       )
  );

  idma_transfer_id_gen #(
    .IdWidth ( 32 )
  ) i_transfer_id_gen (
    .clk_i,
    .rst_ni,
    .issue_i     ( nd_req_valid & nd_req_ready ),
    .retire_i    ( nd_rsp_valid                ),
    .next_o      ( next_id                     ),
    .completed_o ( completed_id                )
  );

  idma_backend_rw_obi #(
    .DataWidth            ( ObiCfg.DataWidth          ),
    .AddrWidth            ( ObiCfg.AddrWidth          ),
    .AxiIdWidth           ( ObiCfg.IdWidth            ),
    .NumAxInFlight        ( NumAxInFlight             ),
    .BufferDepth          ( 3                         ),
    .TFLenWidth           ( TFLenWidth                ),
    .idma_req_t           ( idma_req_t                ),
    .idma_rsp_t           ( idma_rsp_t                ),
    .idma_eh_req_t        ( idma_pkg::idma_eh_req_t   ),
    .idma_busy_t          ( idma_pkg::idma_busy_t     ),
    .obi_req_t            ( dma_obi_req_t             ),
    .obi_rsp_t            ( obi_rsp_t                 ),
    .read_meta_channel_t  ( read_meta_channel_t       ),
    .write_meta_channel_t ( write_meta_channel_t      )
  ) i_backend (
    .clk_i,
    .rst_ni,
    .idma_req_i      ( backend_req          ),
    .req_valid_i     ( backend_req_valid    ),
    .req_ready_o     ( backend_req_ready    ),
    .idma_rsp_o      ( backend_rsp          ),
    .rsp_valid_o     ( backend_rsp_valid    ),
    .rsp_ready_i     ( backend_rsp_ready    ),
    .idma_eh_req_i   ( '0                   ),
    .eh_req_valid_i  ( 1'b0                 ),
    .eh_req_ready_o  (),
    .obi_read_req_o  ( backend_obi_req[0]   ),
    .obi_read_rsp_i  ( internal_obi_rsp[0]  ),
    .obi_write_req_o ( backend_obi_req[1]   ),
    .obi_write_rsp_i ( internal_obi_rsp[1]  ),
    .busy_o          ( backend_busy         )
  );

  // The backend drives only some of the fields of the write requests, not the optional ones.
  // For the island they hold the atomic operation, which would be unknown.
  always_comb begin : proc_a_optional
    internal_obi_req = backend_obi_req;
    for (int i = 0; i < 2; i++) begin
      internal_obi_req[i].a.a_optional = '0;
    end
  end

  // ---------------
  // `rready` conversion
  // ---------------

  for (genvar i = 0; i < 2; i++) begin : gen_rready_convert
    // A response frees a place in the FIFO only in the next cycle: no combinational path from
    // the responses to the requests
    obi_rready_converter #(
      .obi_a_chan_t ( obi_a_chan_t  ),
      .obi_r_chan_t ( obi_r_chan_t  ),
      .Depth        ( NumAxInFlight ),
      .CombRspReq   ( 1'b0          )
    ) i_obi_rready_converter (
      .clk_i,
      .rst_ni,
      .test_mode_i,

      .sbr_a_chan_i ( internal_obi_req[i].a      ),
      .req_i        ( internal_obi_req[i].req    ),
      .gnt_o        ( internal_obi_rsp[i].gnt    ),
      .sbr_r_chan_o ( internal_obi_rsp[i].r      ),
      .rvalid_o     ( internal_obi_rsp[i].rvalid ),
      .rready_i     ( internal_obi_req[i].rready ),

      .mgr_a_chan_o ( obi_req_o[i].a      ),
      .req_o        ( obi_req_o[i].req    ),
      .gnt_i        ( obi_rsp_i[i].gnt    ),
      .mgr_r_chan_i ( obi_rsp_i[i].r      ),
      .rvalid_i     ( obi_rsp_i[i].rvalid )
    );
  end

endmodule
