// ============================================================================
// crc32_core.v  --  IEEE 802.3 CRC-32, 4 bytes per clock
//
//   Poly 0x04C11DB7 (reflected 0xEDB88320), Init 0xFFFFFFFF,
//   RefIn = RefOut = true, XorOut 0xFFFFFFFF   ->  "123456789" = 0xCBF43926
//   (identical to zlib crc32() and the PS-side 256-entry table version)
//
// Byte order: data[7:0] is the FIRST byte in memory (AXI little-endian), so
// bytes are processed 0,1,2,3. keep[i]=0 skips byte i (partial last beat).
// The state register is NOT inverted; result = state ^ 0xFFFFFFFF.
// ============================================================================
`timescale 1ns / 1ps
module crc32_core (
    input  wire [31:0] state_in,
    input  wire [31:0] data,
    input  wire [3:0]  keep,
    output wire [31:0] state_out
);
    function [31:0] crc_byte;
        input [31:0] c;
        input [7:0]  b;
        integer k;
        reg [31:0] x;
        begin
            x = c ^ {24'd0, b};
            for (k = 0; k < 8; k = k + 1)
                x = x[0] ? ((x >> 1) ^ 32'hEDB88320) : (x >> 1);
            crc_byte = x;
        end
    endfunction

    wire [31:0] s0 = keep[0] ? crc_byte(state_in, data[7:0])   : state_in;
    wire [31:0] s1 = keep[1] ? crc_byte(s0,       data[15:8])  : s0;
    wire [31:0] s2 = keep[2] ? crc_byte(s1,       data[23:16]) : s1;
    wire [31:0] s3 = keep[3] ? crc_byte(s2,       data[31:24]) : s2;
    assign state_out = s3;
endmodule
