// The two-stage output shape -- mul -> r1 -> r2 with no adder, r1 in the M bank and r2 in P --
// refused for one defect each. The pattern refuses these on its `ff2` match; every shape here
// passes the pattern's two-stage gate, except where its comment says otherwise.
//
//   first_kept_padded   r1 is 20 bits holding a 16-bit signed product, r2 24 bits; keep on r1
//   first_kept_bad_pad  keep on r1, and r2 is not an extension of r1: the gate must not fire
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
