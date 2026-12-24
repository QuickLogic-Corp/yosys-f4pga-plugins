// Offers the pattern's last check refuses: checks that need the whole offer, made just before the
// pattern accepts it (offer_refused in ql-dspv4.pmg). One module per shape.
//
//   sum_read_twice  s = a*b + p; p <= s + c; q <= s: the first sum has a second reader, q
module sum_read_twice (input clk, input rst, input signed [17:0] a, b, input signed [33:0] c,
                       output reg signed [49:0] p, output reg signed [49:0] q);
  wire signed [49:0] s = a * b + p;
  always @(posedge clk) begin
    if (rst) p <= 0; else p <= s + c;
    q <= s;
  end
endmodule
