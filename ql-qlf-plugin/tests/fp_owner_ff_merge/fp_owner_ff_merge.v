// u_a.ry and u_b.rx register the same input: opt_merge keeps one set for both.
module blk (input clk, input [3:0] x, input [3:0] y, output reg [3:0] q);
    reg [3:0] rx, ry;
    always @(posedge clk) begin
        rx <= x;
        ry <= y;
        q  <= rx ^ ry;
    end
endmodule

// Two stages: the second merges only once the first has.
module pipe (input clk, input [3:0] x, output reg [3:0] q);
    reg [3:0] s;
    always @(posedge clk) begin
        s <= x;
        q <= s;
    end
endmodule

module src (input clk, input [3:0] x, output reg [3:0] q);
    always @(posedge clk) q <= x;
endmodule

// After flatten k is constant, and opt_expr replaces the $and by a connection to u_src.q:
// that joins no flip-flops.
module msk (input [3:0] x, input [3:0] k, output [3:0] y);
    assign y = x & k;
endmodule

module top (input clk, input [3:0] a, input [3:0] b, input [3:0] c, input [3:0] d, input [3:0] e,
            output [3:0] qa, output [3:0] qb, output [3:0] pa, output [3:0] pb, output [3:0] m);
    blk u_a (.clk(clk), .x(a), .y(b), .q(qa));
    blk u_b (.clk(clk), .x(b), .y(c), .q(qb));
    pipe p_a (.clk(clk), .x(d), .q(pa));
    pipe p_b (.clk(clk), .x(d), .q(pb));
    wire [3:0] s;
    src u_src (.clk(clk), .x(e), .q(s));
    msk u_m (.x(s), .k(4'hf), .y(m));
endmodule
