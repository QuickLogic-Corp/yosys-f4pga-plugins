// Offers the pattern's last check refuses: checks that need the whole offer, made just before the
// pattern accepts it. ql-dspv4.pmg calls them through its offer_refused hook; they are
// offer_refused() in ql-dspv4.cc. One module per shape.
//
//   sum_read_twice          s = a*b + p; p <= s + c; q <= s: the first sum has a second reader, q
//   mul_51                  a 51-bit product: wider than the 50-bit P port
//   add_51                  a*b + c with a 50-bit c: the carry makes a 51-bit sum
//   acc_c_51                s = a*b + p; p <= s + c, all 51 bits: the second adder makes it
//   product_cut_add         m = a*b kept at 17 of 35 bits; p = m + c reads 35 bits
//   product_cut_reg         m cut the same way; p <= m, a 35-bit register
//   product_cut_two_stage   m cut; r1 <= m (17 bits); p <= r1 (35 bits)
//   product_cut_wrong_reg   m cut; s = m + c; p <= s + d: p registers the second sum, not the
//                           cell's result
//   product_cut_bad_second  m cut; r1 <= m (35 bits); p <= {r1[0], r1}: p does not extend r1
//   first_sum_cut           t = a*b + c kept at 36 of 37 bits; p <= p + t reads 50 bits
//   first_sum_cut_wide_reg  the same cut; a hand-placed $add sums p (51 bits) and t into u (50 bits);
//                           p <= {u[49], u}: p is wider than the P port
//   m_init_two_stage        r1 <= a*b with power-up value 1; r2 <= r1
//   m_kept_wrong_reg        (* keep *) m <= a*b; s = m + c; p <= s + d: p registers the second
//                           sum, not the cell's result
//   m_kept_other_clock      (* keep *) m <= a*b on clk2; p <= m + c on clk
//   m_init_cut_two_stage    a*b kept at 12 of 16 bits; r1 <= it, power-up value 1; r2 <= r1 at
//                           16 bits
//   m_reset_two_stage       r1 <= a*b, reset to 5; r2 <= r1
//   m_reset_wrong_reg       m <= a*b, reset to 5; s = m + c; p <= s + d: p registers the second
//                           sum, not the cell's result
//   m_reset_other_clock     m <= a*b, reset to 5, on clk2; p <= m + c on clk
//   m_reset_cut_two_stage   a*b kept at 12 of 16 bits; r1 <= it, a hand-placed $sdff with reset 5;
//                           r2 <= r1 at 16 bits
//   m_clock_first_sum_cut   m <= a*b on clk2; t = m + c kept at 36 of 37 bits; p <= p + t on clk
//   m_pad_unsigned          unsigned m <= {x, a*b}; p = m + c: a bit above the product that is
//                           not zero
//   m_pad_wrong_reg         m <= {x, a*b}; s = m + c; p <= s + d: p registers the second sum, not
//                           the cell's result
//   adder_pad_m_register    m <= a*b, signed; p = {1'b0, m} + c: a zero above a signed value
//   adder_pad_wrong_reg     s = {1'b0, a*b} + c; p <= s + d: p registers the second sum, not the
//                           cell's result
//   feedback_wrong_reg      s1 = a*b + c; q <= {1'b1, s1} + q: the second adder cannot join, so q
//                           registers a sum the cell does not make, yet reads back into it
//   feedback_wide_reg       a hand-placed $add sums p (51 bits) and a*b into u (50 bits);
//                           p <= {u[49], u}: p reads back into the adder and is wider than the P
//                           port
//   acc_sub_c               s = p - a*b; p <= s + c: an accumulator that subtracts and adds C
//   product_kept            (* keep *) prod = a*b; p = prod + c
//   product_kept_wrong_reg  (* keep *) prod = a*b; s = prod + c; p <= s + d: p registers the
//                           second sum, not the cell's result
//   product_kept_acc_sub_c  (* keep *) prod = a*b; s = p - prod; p <= s + c: an accumulator that
//                           subtracts and adds C
//   result_kept_two_stage   (* keep *) prod = a*b; r1 <= prod; r2 <= r1
//   result_kept_bad_second  (* keep *) prod = a*b; r1 <= prod; r2 <= {r1[0], r1}: r2 does not
//                           extend r1
//   acc_kept                s = a*b + p; a hand-placed $add marked keep makes t = s + c; p <= t
//   adder_kept_wrong_reg    a hand-placed $add marked keep makes s = a*b + c; p <= s + d: p
//                           registers the second sum, not the cell's result
//   result_reg_kept         (* keep *) p <= a*b
//   result_reg_init_adder   p <= a*b + c, with power-up value 1
//   result_reg_kept_bad_second  (* keep *) k1 <= a*b; k2 <= {k1[0], k1}: k2 does not extend k1
module sum_read_twice (input clk, input rst, input signed [17:0] a, b, input signed [33:0] c,
                       output reg signed [49:0] p, output reg signed [49:0] q);
  wire signed [49:0] s = a * b + p;
  always @(posedge clk) begin
    if (rst) p <= 0; else p <= s + c;
    q <= s;
  end
endmodule

module mul_51 (input signed [32:0] a, input signed [17:0] b, output signed [50:0] p);
  assign p = a * b;
endmodule

module add_51 (input signed [17:0] a, b, input signed [49:0] c, output signed [50:0] p);
  assign p = a * b + c;
endmodule

module acc_c_51 (input clk, input rst, input signed [17:0] a, b, input signed [33:0] c,
                 output reg signed [50:0] p);
  wire signed [50:0] s = a * b + p;
  always @(posedge clk)
    if (rst) p <= 0; else p <= s + c;
endmodule

module product_cut_add (input [16:0] a, input [17:0] b, input [34:0] c, output [34:0] p);
  wire [16:0] m = a * b;
  assign p = m + c;
endmodule

module product_cut_reg (input clk, input [16:0] a, input [17:0] b, output reg [34:0] p);
  wire [16:0] m = a * b;
  always @(posedge clk) p <= m;
endmodule

module product_cut_two_stage (input clk, input [16:0] a, input [17:0] b, output reg [34:0] p);
  wire [16:0] m = a * b;
  reg [16:0] r1;
  always @(posedge clk) begin
    r1 <= m;
    p <= r1;
  end
endmodule

module product_cut_wrong_reg (input clk, input [16:0] a, input [17:0] b, input [34:0] c, input [35:0] d,
                              output reg [35:0] p);
  wire [16:0] m = a * b;
  wire [34:0] s = m + c;
  always @(posedge clk) p <= s + d;
endmodule

module product_cut_bad_second (input clk, input [16:0] a, input [17:0] b, output reg [35:0] p);
  wire [16:0] m = a * b;
  reg [34:0] r1;
  always @(posedge clk) begin
    r1 <= m;
    p <= {r1[0], r1};
  end
endmodule

module first_sum_cut (input clk, input rst, input signed [17:0] a, b, input signed [35:0] c,
                      output reg signed [49:0] p);
  wire signed [35:0] t = a * b + c;
  always @(posedge clk)
    if (rst) p <= 0; else p <= p + t;
endmodule

// The Verilog frontend makes a sum at least as wide as its widest operand, so this adder is an
// RTLIL $add placed by hand (the test reads this file with -icells).
module first_sum_cut_wide_reg (input clk, input signed [17:0] a, b, input signed [35:0] c,
                               output reg signed [50:0] p);
  wire signed [35:0] t = a * b + c;
  wire signed [49:0] u;
  \$add #(.A_SIGNED(1), .B_SIGNED(1), .A_WIDTH(51), .B_WIDTH(36), .Y_WIDTH(50)) sum (.A(p), .B(t), .Y(u));
  always @(posedge clk) p <= {u[49], u};
endmodule

module m_init_two_stage (input clk, input signed [15:0] a, b, output signed [31:0] p);
  reg signed [31:0] r1 = 1;
  reg signed [31:0] r2;
  always @(posedge clk) begin
    r1 <= a * b;
    r2 <= r1;
  end
  assign p = r2;
endmodule

module m_kept_wrong_reg (input clk, input signed [15:0] a, b, input signed [33:0] c, input signed [34:0] d,
                         output reg signed [35:0] p);
  (* keep *) reg signed [31:0] m;
  wire signed [34:0] s = m + c;
  always @(posedge clk) begin
    m <= a * b;
    p <= s + d;
  end
endmodule

module m_kept_other_clock (input clk, clk2, input signed [15:0] a, b, input signed [33:0] c,
                           output reg signed [34:0] p);
  (* keep *) reg signed [31:0] m;
  always @(posedge clk2) m <= a * b;
  always @(posedge clk) p <= m + c;
endmodule

module m_init_cut_two_stage (input clk, input signed [7:0] a, b, output signed [15:0] q);
  wire signed [11:0] p = a * b;
  reg signed [11:0] r1 = 1;
  reg signed [15:0] r2;
  always @(posedge clk) begin
    r1 <= p;
    r2 <= r1;
  end
  assign q = r2;
endmodule

module m_reset_two_stage (input clk, rstn, input signed [15:0] a, b, output signed [31:0] p);
  reg signed [31:0] r1, r2;
  always @(posedge clk) begin
    if (!rstn) r1 <= 5;
    else       r1 <= a * b;
    r2 <= r1;
  end
  assign p = r2;
endmodule

module m_reset_wrong_reg (input clk, rstn, input signed [15:0] a, b, input signed [33:0] c,
                          input signed [34:0] d, output reg signed [35:0] p);
  reg signed [31:0] m;
  wire signed [34:0] s = m + c;
  always @(posedge clk) begin
    if (!rstn) m <= 5;
    else       m <= a * b;
    p <= s + d;
  end
endmodule

module m_reset_other_clock (input clk, clk2, rstn, input signed [15:0] a, b, input signed [33:0] c,
                            output reg signed [34:0] p);
  reg signed [31:0] m;
  always @(posedge clk2)
    if (!rstn) m <= 5;
    else       m <= a * b;
  always @(posedge clk) p <= m + c;
endmodule

// As Verilog, the reset is a $mux before a $dff under -no_opt, and the pattern does not match it
// as a register. So r1 is an RTLIL $sdff placed by hand (the test reads this file with -icells).
module m_reset_cut_two_stage (input clk, rstn, input signed [7:0] a, b, output signed [15:0] q);
  wire signed [11:0] p = a * b;
  wire signed [11:0] q1;
  reg signed [15:0] r2;
  \$sdff #(.WIDTH(12), .CLK_POLARITY(1'b1), .SRST_POLARITY(1'b0), .SRST_VALUE(12'd5)) r1 (.CLK(clk), .SRST(rstn), .D(p), .Q(q1));
  always @(posedge clk) r2 <= q1;
  assign q = r2;
endmodule

module m_clock_first_sum_cut (input clk, clk2, rst, input signed [17:0] a, b, input signed [35:0] c,
                              output reg signed [49:0] p);
  reg signed [35:0] m;
  wire signed [35:0] t = m + c;
  always @(posedge clk2) m <= a * b;
  always @(posedge clk)
    if (rst) p <= 0; else p <= p + t;
endmodule

module m_pad_unsigned (input clk, x, input [15:0] a, b, input [33:0] c, output [34:0] p);
  wire [31:0] prod = a * b;
  reg [32:0] m;
  always @(posedge clk) m <= {x, prod};
  assign p = m + c;
endmodule

module m_pad_wrong_reg (input clk, x, input signed [15:0] a, b, input signed [33:0] c, input signed [34:0] d,
                        output reg signed [35:0] p);
  wire signed [31:0] prod = a * b;
  reg signed [32:0] m;
  wire signed [34:0] s = $signed(m) + c;
  always @(posedge clk) begin
    m <= {x, prod};
    p <= s + d;
  end
endmodule

module adder_pad_m_register (input clk, input signed [15:0] a, b, input signed [33:0] c, output signed [34:0] p);
  reg signed [31:0] m;
  always @(posedge clk) m <= a * b;
  assign p = $signed({1'b0, m}) + c;
endmodule

module adder_pad_wrong_reg (input clk, input signed [15:0] a, b, input signed [33:0] c, input signed [34:0] d,
                            output reg signed [35:0] p);
  wire signed [31:0] prod = a * b;
  wire signed [34:0] s = $signed({1'b0, prod}) + c;
  always @(posedge clk) p <= s + d;
endmodule

module feedback_wrong_reg (input clk, input signed [15:0] a, b, input signed [33:0] c, output reg signed [35:0] q);
  wire signed [34:0] s1 = a * b + c;
  always @(posedge clk) q <= $signed({1'b1, s1}) + q;
endmodule

module feedback_wide_reg (input clk, input signed [15:0] a, b, output reg signed [50:0] p);
  wire signed [31:0] prod = a * b;
  wire signed [49:0] u;
  \$add #(.A_SIGNED(1), .B_SIGNED(1), .A_WIDTH(51), .B_WIDTH(32), .Y_WIDTH(50)) sum (.A(p), .B(prod), .Y(u));
  always @(posedge clk) p <= {u[49], u};
endmodule

module acc_sub_c (input clk, rst, input signed [15:0] a, b, input signed [33:0] c, output reg signed [49:0] p);
  wire signed [49:0] s = p - a * b;
  always @(posedge clk)
    if (rst) p <= 0; else p <= s + c;
endmodule

module product_kept (input signed [15:0] a, b, input signed [33:0] c, output signed [34:0] p);
  (* keep *) wire signed [31:0] prod = a * b;
  assign p = prod + c;
endmodule

module product_kept_wrong_reg (input clk, input signed [15:0] a, b, input signed [33:0] c, input signed [34:0] d,
                               output reg signed [35:0] p);
  (* keep *) wire signed [31:0] prod = a * b;
  wire signed [34:0] s = prod + c;
  always @(posedge clk) p <= s + d;
endmodule

module product_kept_acc_sub_c (input clk, rst, input signed [15:0] a, b, input signed [33:0] c,
                               output reg signed [49:0] p);
  (* keep *) wire signed [31:0] prod = a * b;
  wire signed [49:0] s = p - prod;
  always @(posedge clk)
    if (rst) p <= 0; else p <= s + c;
endmodule

module result_kept_two_stage (input clk, input signed [15:0] a, b, output signed [31:0] p);
  (* keep *) wire signed [31:0] prod = a * b;
  reg signed [31:0] r1, r2;
  always @(posedge clk) begin
    r1 <= prod;
    r2 <= r1;
  end
  assign p = r2;
endmodule

module result_kept_bad_second (input clk, input signed [15:0] a, b, output signed [32:0] p);
  (* keep *) wire signed [31:0] prod = a * b;
  reg signed [31:0] r1;
  reg signed [32:0] r2;
  always @(posedge clk) begin
    r1 <= prod;
    r2 <= {r1[0], r1};
  end
  assign p = r2;
endmodule

module acc_kept (input clk, rst, input signed [15:0] a, b, input signed [33:0] c, output reg signed [49:0] p);
  wire signed [49:0] s = a * b + p;
  wire signed [49:0] t;
  (* keep *) \$add #(.A_SIGNED(1), .B_SIGNED(1), .A_WIDTH(50), .B_WIDTH(34), .Y_WIDTH(50)) second (.A(s), .B(c), .Y(t));
  always @(posedge clk)
    if (rst) p <= 0; else p <= t;
endmodule

module adder_kept_wrong_reg (input clk, input signed [15:0] a, b, input signed [33:0] c, input signed [34:0] d,
                             output reg signed [35:0] p);
  wire signed [31:0] prod = a * b;
  wire signed [34:0] s;
  (* keep *) \$add #(.A_SIGNED(1), .B_SIGNED(1), .A_WIDTH(32), .B_WIDTH(34), .Y_WIDTH(35)) first (.A(prod), .B(c), .Y(s));
  always @(posedge clk) p <= s + d;
endmodule

module result_reg_kept (input clk, input signed [15:0] a, b, output signed [31:0] q);
  (* keep *) reg signed [31:0] p;
  always @(posedge clk) p <= a * b;
  assign q = p;
endmodule

module result_reg_init_adder (input clk, input signed [15:0] a, b, input signed [33:0] c, output reg signed [34:0] p = 1);
  always @(posedge clk) p <= a * b + c;
endmodule

module result_reg_kept_bad_second (input clk, input signed [15:0] a, b, output signed [32:0] p);
  (* keep *) reg signed [31:0] k1;
  reg signed [32:0] k2;
  always @(posedge clk) begin
    k1 <= a * b;
    k2 <= {k1[0], k1};
  end
  assign p = k2;
endmodule
