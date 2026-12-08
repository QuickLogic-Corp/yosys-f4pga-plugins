// Each ROM fills a 6-input LUT, and LUT mapping gives that LUT a new output net.
// Case 1: the ROM is in child c, its reader in p1. Case 2: the ROM is in t, its reader
// in sibling s. Case 3: the ROM is in p3, its reader in child r.
module rom6 (input [5:0] a, output y);
    wire [63:0] bits = 64'h9e37_79b9_7f4a_7c15;
    assign y = bits[a];
endmodule

module xreg (input clk, input y, input e, output reg q);
    always @(posedge clk) q <= y ^ e;
endmodule

module case1 (input clk, input [5:0] a, input e, output reg q);
    wire y;
    rom6 c (.a(a), .y(y));
    always @(posedge clk) q <= y ^ e;
endmodule

module case2 (input clk, input [5:0] a, input e, output q);
    wire y;
    rom6 t (.a(a), .y(y));
    xreg s (.clk(clk), .y(y), .e(e), .q(q));
endmodule

module case3 (input clk, input [5:0] a, input e, output q);
    wire [63:0] bits = 64'h9e37_79b9_7f4a_7c15;
    xreg r (.clk(clk), .y(bits[a]), .e(e), .q(q));
endmodule

module top (input clk, input [17:0] a, input [2:0] e, output [2:0] q);
    case1 p1 (.clk(clk), .a(a[5:0]),   .e(e[0]), .q(q[0]));
    case2 p2 (.clk(clk), .a(a[11:6]),  .e(e[1]), .q(q[1]));
    case3 p3 (.clk(clk), .a(a[17:12]), .e(e[2]), .q(q[2]));
endmodule
