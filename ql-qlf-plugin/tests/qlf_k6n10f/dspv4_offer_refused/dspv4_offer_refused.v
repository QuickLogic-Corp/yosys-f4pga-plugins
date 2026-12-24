// Offers the pattern's last check refuses: checks that need the whole offer, made just before the
// pattern accepts it (offer_refused in ql-dspv4.pmg). One module per shape.
//
//   sum_read_twice  s = a*b + p; p <= s + c; q <= s: the first sum has a second reader, q
//   mul_51          a 51-bit product: wider than the 50-bit P port
//   add_51          a*b + c with a 50-bit c: the carry makes a 51-bit sum
//   acc_c_51        s = a*b + p; p <= s + c, all 51 bits: the second adder makes the wide result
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
