// msb_index.v - position of the highest 1 in a word (a priority encoder).
//
// The hardware version of what std::countl_zero does for the v4 book.
//
// The word is cut into groups (64 bits: 8 groups of 8). Every group finds its own
// highest 1 at the same time, while another small encoder finds the highest group
// that has one. The last step picks that group's answer. Halving the word again
// and again needs less logic, but each step must wait for the one before it, and
// that made it the slowest path of the design.
`default_nettype none

module msb_index #(
    parameter W = 6                 // width of the answer, at least 2; the word has 2^W bits
) (
    input  wire [(1<<W)-1:0] word,
    output wire [W-1:0]      index  // 0 if the word is 0: check that separately
);
    localparam LO_W   = W / 2;      // position inside a group
    localparam HI_W   = W - LO_W;   // which group
    localparam GROUP  = 1 << LO_W;
    localparam GROUPS = 1 << HI_W;

    reg [GROUPS-1:0] any;           // group g has a 1
    reg [LO_W-1:0]   lo [0:GROUPS-1];
    reg [HI_W-1:0]   hi;
    integer g, b;

    always @* begin
        hi = {HI_W{1'b0}};
        for (g = 0; g < GROUPS; g = g + 1) begin
            any[g] = 1'b0;
            lo[g]  = {LO_W{1'b0}};
            for (b = 0; b < GROUP; b = b + 1) begin
                if (word[g*GROUP + b]) begin    // a later (higher) 1 replaces an earlier one
                    any[g] = 1'b1;
                    lo[g]  = b[LO_W-1:0];
                end
            end
            if (any[g]) hi = g[HI_W-1:0];
        end
    end

    assign index = {hi, lo[hi]};
endmodule

`default_nettype wire
