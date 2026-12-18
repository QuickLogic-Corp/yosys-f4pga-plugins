// The same ten split 18K halves in three cell orders. ql_tdpbram_merge must pair them alike.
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
