// ============================================================================
// crc32_axis_top.v  --  CRC32 accelerator for Zynq-7000 (SAMBA_CRC32_PL)
//
//   s_axis_*  AXI4-Stream slave (32-bit) <- AXI DMA M_AXIS_MM2S
//   s_axi_*   AXI4-Lite slave             <- ps7_0_axi_periph (M02_AXI)
//   irq       level-high                  -> xlconcat_0/In1 -> IRQ_F2P[1]
//
// Register map (byte offset):
//   0x00 CTRL       [0] CLEAR (W1, self-clearing): CRC state = 0xFFFFFFFF,
//                       counters = 0, DONE = 0
//                   [1] IRQ_EN (R/W)
//   0x04 STATUS     [0] BUSY  (packet in progress: first beat .. TLAST)
//                   [1] DONE  (R/W1C) set when a beat with TLAST is accepted
//   0x08 CRC_RESULT (RO) CRC of every byte since the last CLEAR
//                        (= state ^ 0xFFFFFFFF). The CRC carries across
//                        packets, so a big file can be sent as many DMA
//                        transfers and read once at the end.
//   0x0C BYTE_CNT   (RO) bytes accepted since CLEAR (low 32 bits)
//   0x10 BEAT_CNT   (RO) stream beats accepted since CLEAR
//   0x14 CYCLE_CNT  (RO) clock cycles spent inside packets since CLEAR
//   0x18 ID         (RO) 0x43524333 ("CRC3")
//
//   irq = IRQ_EN & DONE
// ============================================================================
`timescale 1ns / 1ps
module crc32_axis_top #(
    parameter C_S_AXI_ADDR_WIDTH = 5
)(
    (* X_INTERFACE_INFO = "xilinx.com:signal:clock:1.0 aclk CLK" *)
    (* X_INTERFACE_PARAMETER = "ASSOCIATED_BUSIF s_axi:s_axis, ASSOCIATED_RESET aresetn" *)
    input  wire        aclk,
    (* X_INTERFACE_INFO = "xilinx.com:signal:reset:1.0 aresetn RST" *)
    (* X_INTERFACE_PARAMETER = "POLARITY ACTIVE_LOW" *)
    input  wire        aresetn,
    (* X_INTERFACE_INFO = "xilinx.com:signal:interrupt:1.0 irq INTERRUPT" *)
    (* X_INTERFACE_PARAMETER = "SENSITIVITY LEVEL_HIGH" *)
    output wire        irq,

    // ---------------- AXI4-Stream slave ----------------
    input  wire [31:0] s_axis_tdata,
    input  wire [3:0]  s_axis_tkeep,
    input  wire        s_axis_tlast,
    input  wire        s_axis_tvalid,
    output wire        s_axis_tready,

    // ---------------- AXI4-Lite slave ----------------
    input  wire [C_S_AXI_ADDR_WIDTH-1:0] s_axi_awaddr,
    input  wire [2:0]  s_axi_awprot,
    input  wire        s_axi_awvalid,
    output reg         s_axi_awready,
    input  wire [31:0] s_axi_wdata,
    input  wire [3:0]  s_axi_wstrb,
    input  wire        s_axi_wvalid,
    output reg         s_axi_wready,
    output wire [1:0]  s_axi_bresp,
    output reg         s_axi_bvalid,
    input  wire        s_axi_bready,
    input  wire [C_S_AXI_ADDR_WIDTH-1:0] s_axi_araddr,
    input  wire [2:0]  s_axi_arprot,
    input  wire        s_axi_arvalid,
    output reg         s_axi_arready,
    output reg  [31:0] s_axi_rdata,
    output wire [1:0]  s_axi_rresp,
    output reg         s_axi_rvalid,
    input  wire        s_axi_rready
);
    localparam [31:0] ID_VALUE = 32'h4352_4333;

    reg  [31:0] crc_state;
    reg  [31:0] byte_cnt, beat_cnt, cycle_cnt;
    reg         in_pkt, done_r, irq_en;
    reg         rst_q;

    assign s_axis_tready = rst_q;          // consumes one beat every clock
    assign s_axi_bresp   = 2'b00;
    assign s_axi_rresp   = 2'b00;
    assign irq           = irq_en & done_r;

    // ---------------- CRC datapath ----------------
    wire [31:0] crc_next;
    crc32_core u_core (
        .state_in (crc_state),
        .data     (s_axis_tdata),
        .keep     (s_axis_tkeep),
        .state_out(crc_next)
    );
    wire beat = s_axis_tvalid & s_axis_tready;
    wire [2:0] nbytes = s_axis_tkeep[0] + s_axis_tkeep[1] + s_axis_tkeep[2] + s_axis_tkeep[3];

    // ---------------- AXI-Lite write ----------------
    wire [C_S_AXI_ADDR_WIDTH-3:0] waddr = s_axi_awaddr[C_S_AXI_ADDR_WIDTH-1:2];
    wire [C_S_AXI_ADDR_WIDTH-3:0] raddr = s_axi_araddr[C_S_AXI_ADDR_WIDTH-1:2];
    wire wr_go     = s_axi_awvalid && s_axi_wvalid && !s_axi_awready && !s_axi_bvalid;
    wire clear     = wr_go && waddr == 0 && s_axi_wdata[0];
    wire done_w1c  = wr_go && waddr == 1 && s_axi_wdata[1];

    always @(posedge aclk) begin
        if (!aresetn) begin
            rst_q         <= 1'b0;
            s_axi_awready <= 1'b0;
            s_axi_wready  <= 1'b0;
            s_axi_bvalid  <= 1'b0;
            irq_en        <= 1'b0;
            done_r        <= 1'b0;
            in_pkt        <= 1'b0;
            crc_state     <= 32'hFFFF_FFFF;
            byte_cnt      <= 32'd0;
            beat_cnt      <= 32'd0;
            cycle_cnt     <= 32'd0;
        end else begin
            rst_q <= 1'b1;

            // AXI-Lite write handshake
            if (s_axi_awready) begin
                s_axi_awready <= 1'b0;
                s_axi_wready  <= 1'b0;
                s_axi_bvalid  <= 1'b1;
            end else if (wr_go) begin
                s_axi_awready <= 1'b1;
                s_axi_wready  <= 1'b1;
                if (waddr == 0) irq_en <= s_axi_wdata[1];
            end else if (s_axi_bvalid && s_axi_bready) begin
                s_axi_bvalid <= 1'b0;
            end

            // stream datapath
            if (clear) begin
                crc_state <= 32'hFFFF_FFFF;
                byte_cnt  <= 32'd0;
                beat_cnt  <= 32'd0;
                cycle_cnt <= 32'd0;
                in_pkt    <= 1'b0;
                done_r    <= 1'b0;
            end else begin
                if (in_pkt || beat) cycle_cnt <= cycle_cnt + 1'b1;
                if (beat) begin
                    crc_state <= crc_next;
                    byte_cnt  <= byte_cnt + nbytes;
                    beat_cnt  <= beat_cnt + 1'b1;
                    in_pkt    <= !s_axis_tlast;
                end
                if (done_w1c)                 done_r <= 1'b0;
                if (beat && s_axis_tlast)     done_r <= 1'b1;
            end
        end
    end

    // ---------------- AXI-Lite read ----------------
    reg [31:0] rd_mux;
    always @(*) begin
        case (raddr)
            3'd0: rd_mux = {30'd0, irq_en, 1'b0};
            3'd1: rd_mux = {30'd0, done_r, in_pkt};
            3'd2: rd_mux = ~crc_state;
            3'd3: rd_mux = byte_cnt;
            3'd4: rd_mux = beat_cnt;
            3'd5: rd_mux = cycle_cnt;
            3'd6: rd_mux = ID_VALUE;
            default: rd_mux = 32'd0;
        endcase
    end

    always @(posedge aclk) begin
        if (!aresetn) begin
            s_axi_arready <= 1'b0;
            s_axi_rvalid  <= 1'b0;
            s_axi_rdata   <= 32'd0;
        end else begin
            if (s_axi_arready) begin
                s_axi_arready <= 1'b0;
                s_axi_rvalid  <= 1'b1;
                s_axi_rdata   <= rd_mux;
            end else if (s_axi_arvalid && !s_axi_rvalid) begin
                s_axi_arready <= 1'b1;
            end
            if (s_axi_rvalid && s_axi_rready)
                s_axi_rvalid <= 1'b0;
        end
    end
endmodule
