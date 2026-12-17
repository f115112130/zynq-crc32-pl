// ============================================================================
// tb_crc32.v  --  testbench for crc32_axis_top (behaves like AXI DMA MM2S)
//
// plusargs:
//   +DATA=<hex file, 1 byte per line>  +N=<bytes>
//   +CHUNK=<bytes per DMA transfer (TLAST at the end of each)>
//   +GAP=<0..99 % of cycles with TVALID low>  +SEED=<n>
//   +MIDCLEAR   send 16 junk bytes first, CLEAR, then the real data
// prints: RESULT crc=<hex> bytes=<n> beats=<n> cycles=<n> irqs=<n> status=PASS|FAIL
// ============================================================================
`timescale 1ns / 1ps
module tb_crc32;
    reg clk = 0, rstn = 0;
    always #5 clk = ~clk;

    reg  [4:0]  awaddr = 0, araddr = 0;
    reg         awvalid = 0, wvalid = 0, arvalid = 0;
    reg  [31:0] wdata = 0;
    wire        awready, wready, bvalid, arready, rvalid;
    wire [1:0]  bresp, rresp;
    wire [31:0] rdata;
    wire        irq;

    reg  [31:0] tdata = 0;
    reg  [3:0]  tkeep = 0;
    reg         tlast = 0, tvalid = 0;
    wire        tready;

    crc32_axis_top dut (
        .aclk(clk), .aresetn(rstn), .irq(irq),
        .s_axis_tdata(tdata), .s_axis_tkeep(tkeep), .s_axis_tlast(tlast),
        .s_axis_tvalid(tvalid), .s_axis_tready(tready),
        .s_axi_awaddr(awaddr), .s_axi_awprot(3'b0), .s_axi_awvalid(awvalid), .s_axi_awready(awready),
        .s_axi_wdata(wdata), .s_axi_wstrb(4'hF), .s_axi_wvalid(wvalid), .s_axi_wready(wready),
        .s_axi_bresp(bresp), .s_axi_bvalid(bvalid), .s_axi_bready(1'b1),
        .s_axi_araddr(araddr), .s_axi_arprot(3'b0), .s_axi_arvalid(arvalid), .s_axi_arready(arready),
        .s_axi_rdata(rdata), .s_axi_rresp(rresp), .s_axi_rvalid(rvalid), .s_axi_rready(1'b1)
    );

    task axil_write; input [4:0] a; input [31:0] d; begin
        @(negedge clk); awaddr = a; wdata = d; awvalid = 1; wvalid = 1;
        @(negedge clk); while (!awready) @(negedge clk);
        @(negedge clk); awvalid = 0; wvalid = 0;
        while (!bvalid) @(negedge clk);
        @(negedge clk);
    end endtask

    task axil_read; input [4:0] a; output [31:0] d; begin
        @(negedge clk); araddr = a; arvalid = 1;
        @(negedge clk); while (!arready) @(negedge clk);
        @(negedge clk); arvalid = 0;
        while (!rvalid) @(negedge clk);
        d = rdata;
        @(negedge clk);
    end endtask

    reg [7:0] mem [0:(1<<22)-1];
    integer N, CHUNK, GAP, SEED, pos, cend, b, k, irqs, timeout;
    reg [8*256-1:0] data_file;
    reg [31:0] r_crc, r_bytes, r_beats, r_cycles, r_id, r_st;
    reg fail;

    // drive one beat (bytes pos..pos+cnt-1), honouring TREADY and random gaps
    task send_beat; input integer p; input integer cnt; input last; integer i; begin
        @(negedge clk);
        while ((($random(SEED) & 32'h7fffffff) % 100) < GAP) begin
            tvalid = 0; @(negedge clk);
        end
        tdata = 32'hDEAD_BEEF;   // garbage in unused lanes
        tkeep = 0;
        for (i = 0; i < 4; i = i + 1)
            if (i < cnt) begin tdata[8*i +: 8] = mem[p + i]; tkeep[i] = 1'b1; end
        tlast = last; tvalid = 1;
        @(posedge clk); while (!tready) @(posedge clk);
        #1;
        tvalid = 0; tlast = 0;
    end endtask

    initial begin
        if (!$value$plusargs("N=%d", N))         N = 9;
        if (!$value$plusargs("CHUNK=%d", CHUNK)) CHUNK = N;
        if (!$value$plusargs("GAP=%d", GAP))     GAP = 0;
        if (!$value$plusargs("SEED=%d", SEED))   SEED = 1;
        if (!$value$plusargs("DATA=%s", data_file)) data_file = "data.hex";
        if (N > 0) $readmemh(data_file, mem, 0, N - 1);
        fail = 0; irqs = 0;

        repeat (4) @(posedge clk); rstn = 1; repeat (3) @(posedge clk);

        axil_read(5'h18, r_id);
        if (r_id !== 32'h43524333) begin $display("bad ID %h", r_id); fail = 1; end
        axil_read(5'h08, r_crc);
        if (r_crc !== 32'h0) begin $display("CRC of empty input should be 0, got %h", r_crc); fail = 1; end

        if ($test$plusargs("MIDCLEAR")) begin
            for (k = 0; k < 16; k = k + 4) send_beat(0, 4, k == 12);   // junk packet
            repeat (2) @(posedge clk);
        end
        axil_write(5'h00, 32'h3);          // CLEAR | IRQ_EN
        axil_read (5'h04, r_st);
        if (r_st[1:0] !== 2'b00) begin $display("status after CLEAR %h", r_st); fail = 1; end

        pos = 0;
        while (pos < N) begin
            cend = (pos + CHUNK < N) ? pos + CHUNK : N;
            b = pos;
            while (b < cend) begin
                send_beat(b, (cend - b >= 4) ? 4 : cend - b, (cend - b) <= 4);
                b = b + 4;
            end
            timeout = 0;
            while (!irq && timeout < 1000) begin @(posedge clk); timeout = timeout + 1; end
            if (!irq) begin $display("no irq after packet ending at %0d", cend); fail = 1; end
            else irqs = irqs + 1;
            axil_write(5'h04, 32'h2);       // W1C DONE
            if (irq) begin $display("irq not cleared"); fail = 1; end
            pos = cend;
        end

        axil_read(5'h08, r_crc);
        axil_read(5'h0C, r_bytes);
        axil_read(5'h10, r_beats);
        axil_read(5'h14, r_cycles);
        if (r_bytes != N) begin $display("BYTE_CNT %0d != %0d", r_bytes, N); fail = 1; end
        $display("RESULT crc=%08h bytes=%0d beats=%0d cycles=%0d irqs=%0d status=%s",
                 r_crc, r_bytes, r_beats, r_cycles, irqs, fail ? "FAIL" : "PASS");
        $finish;
    end
endmodule
