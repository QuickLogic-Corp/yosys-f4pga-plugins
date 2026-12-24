// The two-stage output shape -- mul -> r1 -> r2 with no adder, r1 in the M bank and r2 in P --
// refused for one defect each. The pattern refuses these on its `ff2` match; every shape here
// passes the pattern's two-stage gate, except where its comment says otherwise.
//
//   first_kept_padded   r1 is 20 bits holding a 16-bit signed product, r2 24 bits; keep on r1
//   first_kept_bad_pad  keep on r1, and r2 is not an extension of r1: the gate must not fire
//   second_other_clock  r1 and r2 on different clocks
//   second_other_clock_padded       the same, padded as in first_kept_padded
//   second_other_clock_bad_pad      the same, and r2 is not an extension of r1: no gate
//   second_other_clock_first_init   the same, and r1 has power-up value 1
//   second_other_clock_first_reset  the same, and r1 resets to 5
//   second_kept         keep on r2's output wire
//   second_cell_kept    no attribute here; the .tcl puts keep on r2's cell
//   second_init         r2 has power-up value 1
//   second_kept_padded       keep on r2, padded as in first_kept_padded
//   second_kept_bad_pad      keep on r2, and r2 is not an extension of r1: no gate
//   second_kept_first_init   keep on r2, and r1 has power-up value 1
//   second_kept_first_reset  keep on r2, and r1 resets to 5
//   second_other_clock_unsigned    two clocks; an unsigned product, so the padding is zeros
//   second_kept_unsigned           keep on r2; the same unsigned padding
//   second_other_clock_full_width  two clocks; a 50-bit product, so r1 is exactly as wide as P
//   second_kept_full_width         keep on r2; the same 50-bit registers
module first_kept_padded (input clk, input signed [7:0] a, b, output signed [23:0] p);
  (* keep *) reg signed [19:0] r1;
  reg signed [23:0] r2;
  always @(posedge clk) begin
    r1 <= a * b;
    r2 <= r1;
  end
  assign p = r2;
endmodule

module first_kept_bad_pad (input clk, input signed [15:0] a, b, output signed [32:0] p);
  (* keep *) reg signed [31:0] r1;
  reg signed [32:0] r2;
  always @(posedge clk) begin
    r1 <= a * b;
    r2 <= {r1[0], r1};
  end
  assign p = r2;
endmodule

module second_other_clock (input clk, clk2, input signed [15:0] a, b, output signed [31:0] p);
  reg signed [31:0] r1, r2;
  always @(posedge clk) r1 <= a * b;
  always @(posedge clk2) r2 <= r1;
  assign p = r2;
endmodule

module second_other_clock_padded (input clk, clk2, input signed [7:0] a, b, output signed [23:0] p);
  reg signed [19:0] r1;
  reg signed [23:0] r2;
  always @(posedge clk) r1 <= a * b;
  always @(posedge clk2) r2 <= r1;
  assign p = r2;
endmodule

module second_other_clock_bad_pad (input clk, clk2, input signed [15:0] a, b, output signed [32:0] p);
  reg signed [31:0] r1;
  reg signed [32:0] r2;
  always @(posedge clk) r1 <= a * b;
  always @(posedge clk2) r2 <= {r1[0], r1};
  assign p = r2;
endmodule

module second_other_clock_first_init (input clk, clk2, input signed [15:0] a, b, output signed [31:0] p);
  reg signed [31:0] r1 = 1;
  reg signed [31:0] r2;
  always @(posedge clk) r1 <= a * b;
  always @(posedge clk2) r2 <= r1;
  assign p = r2;
endmodule

module second_other_clock_first_reset (input clk, clk2, rstn, input signed [15:0] a, b, output signed [31:0] p);
  reg signed [31:0] r1, r2;
  always @(posedge clk)
    if (!rstn) r1 <= 5;
    else       r1 <= a * b;
  always @(posedge clk2) r2 <= r1;
  assign p = r2;
endmodule

module second_kept (input clk, input signed [15:0] a, b, output signed [31:0] p);
  reg signed [31:0] r1;
  (* keep *) reg signed [31:0] r2;
  always @(posedge clk) begin
    r1 <= a * b;
    r2 <= r1;
  end
  assign p = r2;
endmodule

module second_cell_kept (input clk, input signed [15:0] a, b, output signed [31:0] p);
  reg signed [31:0] r1, r2;
  always @(posedge clk) begin
    r1 <= a * b;
    r2 <= r1;
  end
  assign p = r2;
endmodule

module second_init (input clk, input signed [15:0] a, b, output signed [31:0] p);
  reg signed [31:0] r1;
  reg signed [31:0] r2 = 1;
  always @(posedge clk) begin
    r1 <= a * b;
    r2 <= r1;
  end
  assign p = r2;
endmodule

module second_kept_padded (input clk, input signed [7:0] a, b, output signed [23:0] p);
  reg signed [19:0] r1;
  (* keep *) reg signed [23:0] r2;
  always @(posedge clk) begin
    r1 <= a * b;
    r2 <= r1;
  end
  assign p = r2;
endmodule

module second_kept_bad_pad (input clk, input signed [15:0] a, b, output signed [32:0] p);
  reg signed [31:0] r1;
  (* keep *) reg signed [32:0] r2;
  always @(posedge clk) begin
    r1 <= a * b;
    r2 <= {r1[0], r1};
  end
  assign p = r2;
endmodule

module second_kept_first_init (input clk, input signed [15:0] a, b, output signed [31:0] p);
  reg signed [31:0] r1 = 1;
  (* keep *) reg signed [31:0] r2;
  always @(posedge clk) begin
    r1 <= a * b;
    r2 <= r1;
  end
  assign p = r2;
endmodule

module second_kept_first_reset (input clk, rstn, input signed [15:0] a, b, output signed [31:0] p);
  reg signed [31:0] r1;
  (* keep *) reg signed [31:0] r2;
  always @(posedge clk) begin
    if (!rstn) r1 <= 5;
    else       r1 <= a * b;
    r2 <= r1;
  end
  assign p = r2;
endmodule

module second_other_clock_unsigned (input clk, clk2, input [7:0] a, b, output [23:0] p);
  reg [19:0] r1;
  reg [23:0] r2;
  always @(posedge clk) r1 <= a * b;
  always @(posedge clk2) r2 <= r1;
  assign p = r2;
endmodule

module second_kept_unsigned (input clk, input [7:0] a, b, output [23:0] p);
  reg [19:0] r1;
  (* keep *) reg [23:0] r2;
  always @(posedge clk) begin
    r1 <= a * b;
    r2 <= r1;
  end
  assign p = r2;
endmodule

module second_other_clock_full_width (input clk, clk2, input signed [31:0] a, input signed [17:0] b, output signed [49:0] p);
  reg signed [49:0] r1, r2;
  always @(posedge clk) r1 <= a * b;
  always @(posedge clk2) r2 <= r1;
  assign p = r2;
endmodule

module second_kept_full_width (input clk, input signed [31:0] a, input signed [17:0] b, output signed [49:0] p);
  reg signed [49:0] r1;
  (* keep *) reg signed [49:0] r2;
  always @(posedge clk) begin
    r1 <= a * b;
    r2 <= r1;
  end
  assign p = r2;
endmodule
