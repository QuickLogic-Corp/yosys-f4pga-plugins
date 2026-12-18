// The same split 18K halves in several cell orders. The BRAM merge passes must pair them alike.
`define HALF(NAME, CLK, BIT) \
    \$__QLF_TDP36K #(.OPTION_SPLIT(1)) NAME (.PORT_A_CLK(CLK), .PORT_B_CLK(CLK), .PORT_A_CLK_EN(1'b0), .PORT_B_CLK_EN(1'b0), \
        .PORT_A_ADDR(a), .PORT_B_ADDR(14'b0), .PORT_A_WR_DATA(18'b0), .PORT_B_WR_DATA(18'b0), .PORT_A_WR_EN(1'b0), .PORT_B_WR_EN(1'b0), \
        .PORT_A_WR_BE(2'b0), .PORT_B_WR_BE(2'b0), .PORT_A_RD_DATA(q[BIT]), .PORT_B_RD_DATA());

module in_order(input clk, input clk2, input [13:0] a, output [9:0] q);
    `HALF(\u_core.stage[1].rom[0].mem , clk, 0)
    `HALF(\u_core.stage[1].rom[1].mem , clk, 1)
    `HALF(\u_core.stage[2].rom[0].mem , clk, 2)
    `HALF(\u_core.stage[2].rom[1].mem , clk, 3)
    `HALF(\u_core.stage[10].rom[0].mem , clk, 4)
    `HALF(\u_core.stage[10].rom[1].mem , clk, 5)
    `HALF(\u_core.stage[2].extra.mem , clk, 6)
    `HALF(\u_io.fifo.mem , clk, 7)
    `HALF(\u_io.rx.mem.0 , clk2, 8)
    `HALF(\u_io.rx.mem.1 , clk2, 9)
endmodule

module reversed(input clk, input clk2, input [13:0] a, output [9:0] q);
    `HALF(\u_io.rx.mem.1 , clk2, 9)
    `HALF(\u_io.rx.mem.0 , clk2, 8)
    `HALF(\u_io.fifo.mem , clk, 7)
    `HALF(\u_core.stage[2].extra.mem , clk, 6)
    `HALF(\u_core.stage[10].rom[1].mem , clk, 5)
    `HALF(\u_core.stage[10].rom[0].mem , clk, 4)
    `HALF(\u_core.stage[2].rom[1].mem , clk, 3)
    `HALF(\u_core.stage[2].rom[0].mem , clk, 2)
    `HALF(\u_core.stage[1].rom[1].mem , clk, 1)
    `HALF(\u_core.stage[1].rom[0].mem , clk, 0)
endmodule

module shuffled(input clk, input clk2, input [13:0] a, output [9:0] q);
    `HALF(\u_io.fifo.mem , clk, 7)
    `HALF(\u_core.stage[2].rom[0].mem , clk, 2)
    `HALF(\u_io.rx.mem.1 , clk2, 9)
    `HALF(\u_core.stage[1].rom[0].mem , clk, 0)
    `HALF(\u_core.stage[10].rom[1].mem , clk, 5)
    `HALF(\u_core.stage[2].extra.mem , clk, 6)
    `HALF(\u_core.stage[2].rom[1].mem , clk, 3)
    `HALF(\u_io.rx.mem.0 , clk2, 8)
    `HALF(\u_core.stage[1].rom[1].mem , clk, 1)
    `HALF(\u_core.stage[10].rom[0].mem , clk, 4)
endmodule

`define SDP_HALF(NAME, CLK, BIT) \
    \$__QLF_SDP36K #(.OPTION_SPLIT(1)) NAME (.PORT_W_CLK(CLK), .PORT_R_CLK(CLK), .PORT_W_ADDR(a), .PORT_R_ADDR(a), \
        .PORT_W_WR_EN(1'b0), .PORT_W_WR_DATA(18'b0), .PORT_W_WR_BE(2'b0), .PORT_R_RD_EN(1'b1), .PORT_R_RD_DATA(q[BIT]));

module sdp_in_order(input clk, input clk2, input [13:0] a, output [3:0] q);
    `SDP_HALF(\u.s[1].a , clk, 0)
    `SDP_HALF(\u.s[1].b , clk, 1)
    `SDP_HALF(\u.s[2].a , clk, 2)
    `SDP_HALF(\u.s[2].b , clk, 3)
endmodule

module sdp_shuffled(input clk, input clk2, input [13:0] a, output [3:0] q);
    `SDP_HALF(\u.s[2].b , clk, 3)
    `SDP_HALF(\u.s[1].a , clk, 0)
    `SDP_HALF(\u.s[2].a , clk, 2)
    `SDP_HALF(\u.s[1].b , clk, 1)
endmodule

// Three halves: the closest two merge, one is left.
module odd(input clk, input clk2, input [13:0] a, output [2:0] q);
    `HALF(\u.x.mem , clk, 0)
    `HALF(\u.y[0].mem , clk, 1)
    `HALF(\u.y[1].mem , clk, 2)
endmodule

// m.1 and m.01 pad to the same key: the first half must not follow cell order.
module tie_ab(input clk, input clk2, input [13:0] a, output [1:0] q);
    `HALF(\m.1 , clk, 0)
    `HALF(\m.01 , clk, 1)
endmodule

module tie_ba(input clk, input clk2, input [13:0] a, output [1:0] q);
    `HALF(\m.01 , clk, 1)
    `HALF(\m.1 , clk, 0)
endmodule
