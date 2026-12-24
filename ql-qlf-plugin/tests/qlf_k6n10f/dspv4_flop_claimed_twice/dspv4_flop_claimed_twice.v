// A flop one DSP has taken as an operand register must not be taken again by a second DSP.
// The first multiply is declared first, so the matcher offers it first: its C operand walk
// queues the flop for removal. The second multiply is then offered the same flop. Taking it
// would hand the flop to module->remove() twice -- a crash, not a wrong netlist.
//
//   m_and_p       x is the second multiply's product register: offered as its M and as its P.
//                 Only the P offer could take x. With no adder the cell ignores an M offer, and
//                 an adder that reads x was taken with x. So refusing the M offer leaves only a
//                 debug line; the .tcl counts it.
//   second_stage  x is the second multiply's second register: offered as its second stage
module m_and_p (input clk, input signed [15:0] a1, b1, a2, b2, output signed [34:0] p1);
  reg signed [31:0] x;
  assign p1 = a1 * b1 + x;
  always @(posedge clk) x <= a2 * b2;
endmodule

module second_stage (input clk, input signed [15:0] a1, b1, a2, b2, output signed [34:0] p1);
  reg signed [31:0] r1, x;
  assign p1 = a1 * b1 + x;
  always @(posedge clk) begin
    r1 <= a2 * b2;
    x <= r1;
  end
endmodule
