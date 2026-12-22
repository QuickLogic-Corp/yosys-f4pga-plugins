module mul (input [7:0] a, input [7:0] b, output [15:0] p);
    assign p = a * b;
endmodule

// The product drives only a private net, the D of p, which opt_clean deletes once opt_merge
// has folded the multiplier into another.
module rmul (input clk, input [7:0] a, input [7:0] b, output reg [15:0] p);
    always @(posedge clk) p <= a * b;
endmodule

module src (input clk, input [7:0] x, output reg [7:0] q);
    always @(posedge clk) q <= x;
endmodule

// After flatten k is 1, and opt_expr replaces the $mul by a connection to u_src.q: that
// gives u_src's flip-flops no other owner.
module one (input [7:0] x, input [7:0] k, output [15:0] y);
    assign y = x * k;
endmodule

module top (input clk, input [7:0] a, input [7:0] b, input [7:0] e,
            output [15:0] p0, output [15:0] p1, output [15:0] r0, output [15:0] r1, output [15:0] y);
    mul u_a (.a(a), .b(b), .p(p0));
    mul u_b (.a(a), .b(b), .p(p1));
    rmul v_a (.clk(clk), .a(a), .b(b), .p(r0));
    rmul v_b (.clk(clk), .a(a), .b(b), .p(r1));
    wire [7:0] s;
    src u_src (.clk(clk), .x(e), .q(s));
    one u_one (.x(s), .k(8'd1), .y(y));
endmodule
