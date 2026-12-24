// Shapes that sit next to a refusal and must still fold. The refusal tests for the checks being moved
// from emit() into the pattern (ql-dspv4.pmg) assert what is NOT absorbed; this one asserts what is,
// so a guard that is too strict shows up here. Every shape must stay green before and after each move.
//
//   two_stage  mul -> reg -> reg, same clock, power-up value 0 on both: M and P banks
//   two_stage_padded  the same, with r1 wider than the product and r2 wider than r1, each
//              holding the narrower value sign-extended
//   two_dsps   two multiplies, one output register each: neither register is claimed twice
//   adder_m    mul -> reg -> add: an M register that is allowed in (power-up value 0)
//   adder_m_reset_zero  the same, with the M register resetting to 0, as the M bank does
//   adder_m_registered  mul -> reg -> add -> reg, both registers on one clock: M and P banks
//   adder_m_padded  mul -> reg -> add, the M register one bit wider than the product and holding
//              it sign-extended
//   adder_padded  mul -> add, the adder's operand one bit wider than the product and holding it
//              sign-extended
//   adder_padded_unsigned  the same, unsigned: a zero above the product
//   acc_50     a 50-bit accumulator: exactly the P port
//   mul_50     a 32x18 multiply: a 50-bit product, exactly the P port
//   acc_c_50   s = a*b + p; p <= s + c at 50 bits: the second adder's result, exactly the P port
//   acc_c_49   the same at 49 bits
module two_stage (input clk, input signed [15:0] a, b, output signed [31:0] p);
  reg signed [31:0] r1 = 0;
  reg signed [31:0] r2 = 0;
  always @(posedge clk) begin
    r1 <= a * b;
    r2 <= r1;
  end
  assign p = r2;
endmodule

module two_stage_padded (input clk, input signed [7:0] a, b, output signed [23:0] p);
  reg signed [19:0] r1 = 0;
  reg signed [23:0] r2 = 0;
  always @(posedge clk) begin
    r1 <= a * b;
    r2 <= r1;
  end
  assign p = r2;
endmodule

module two_dsps (input clk, input signed [15:0] a, b, c, d, output signed [31:0] p, q);
  reg signed [31:0] rp, rq;
  always @(posedge clk) begin
    rp <= a * b;
    rq <= c * d;
  end
  assign p = rp;
  assign q = rq;
endmodule

module adder_m (input clk, input signed [15:0] a, b, input signed [33:0] c, output signed [34:0] p);
  reg signed [31:0] m = 0;
  always @(posedge clk) m <= a * b;
  assign p = m + c;
endmodule

module adder_m_reset_zero (input clk, rstn, input signed [15:0] a, b, input signed [33:0] c,
                           output signed [34:0] p);
  reg signed [31:0] m;
  always @(posedge clk)
    if (!rstn) m <= 0;
    else       m <= a * b;
  assign p = m + c;
endmodule

module adder_m_registered (input clk, input signed [15:0] a, b, input signed [33:0] c,
                           output reg signed [34:0] p);
  reg signed [31:0] m;
  always @(posedge clk) begin
    m <= a * b;
    p <= m + c;
  end
endmodule

module adder_m_padded (input clk, input signed [15:0] a, b, input signed [33:0] c, output signed [34:0] p);
  wire signed [31:0] prod = a * b;
  reg signed [32:0] m;
  always @(posedge clk) m <= prod;
  assign p = m + c;
endmodule

module adder_padded (input signed [15:0] a, b, input signed [33:0] c, output signed [34:0] p);
  wire signed [31:0] prod = a * b;
  assign p = $signed({prod[31], prod}) + c;
endmodule

module adder_padded_unsigned (input [15:0] a, b, input [33:0] c, output [34:0] p);
  wire [31:0] prod = a * b;
  assign p = {1'b0, prod} + c;
endmodule

module acc_50 (input clk, input signed [15:0] a, b, output signed [49:0] p);
  reg signed [49:0] acc;
  always @(posedge clk) acc <= acc + a * b;
  assign p = acc;
endmodule

module mul_50 (input signed [31:0] a, input signed [17:0] b, output signed [49:0] p);
  assign p = a * b;
endmodule

module acc_c_50 (input clk, input rst, input signed [17:0] a, b, input signed [33:0] c, output reg signed [49:0] p);
  wire signed [49:0] s = a * b + p;
  always @(posedge clk)
    if (rst) p <= 0; else p <= s + c;
endmodule

module acc_c_49 (input clk, input rst, input signed [17:0] a, b, input signed [33:0] c, output reg signed [48:0] p);
  wire signed [48:0] s = a * b + p;
  always @(posedge clk)
    if (rst) p <= 0; else p <= s + c;
endmodule
