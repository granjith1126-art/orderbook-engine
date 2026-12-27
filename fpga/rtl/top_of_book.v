// top_of_book.v - keeps the best bid and best ask of one instrument, in hardware.
//
// Input:  a stream of changes to price levels, "add 40 to the bid level 17" or
//         "take 10 from the ask level 21", up to one per clock cycle, with no
//         need to pause, even when every change hits the same level.
// Output: the best bid and ask (level number and total quantity) after each
//         request, a fixed LATENCY = 13 clock cycles after its last change.
//
// Same idea as the v4 C++ book: an array of quantities indexed by price level,
// and a bitmap of non-empty levels to find the next best price without a walk.
// The bitmap has two layers. With the default 64 x 64 = 4096 levels per side:
//
//     summary: 64 bits, bit h = "leaf word h is not zero"
//     leaf:    64 words of 64 bits, bit l of word h = "level h*64 + l has quantity"
//
// Highest 1 in the summary, then highest 1 in that leaf word = best level.
//
// ONE SEARCH FOR BOTH SIDES. The best bid is the highest level but the best ask
// is the lowest. Ask level numbers are inverted on the way in (key = ~level), so
// "best" always means "highest key", and inverted back on the way out.
//
// WHY SOME MEMORIES EXIST TWICE. Up to 13 changes are in the pipeline at once.
// The answer for change k must not see change k+1, which is one stage behind
// it. So every stage that reads the book has its own copy, and each change
// writes that copy when it passes that stage:
//
//     qty_a   read and updated to compute the level's new quantity
//     leaf_a  read and updated to compute the new leaf word
//     leaf_b  read to find the best level
//     qty_b   read to get the quantity of the best level
//
// Stages (sN_ = registers holding the change while it is in stage N):
//
//      1  read the level's old quantity from qty_a (block RAM)
//      2    ... block RAM output register
//      3  old quantity +/- change
//      4  write qty_a; set or clear the level's bit in leaf_a
//      5  set or clear the leaf word's bit in the summary
//      6  highest 1 in the summary; write leaf_b
//      7  read that leaf word from leaf_b
//      8  highest 1 in the leaf word: the best level is known
//      9  read its quantity from qty_b (block RAM); write qty_b
//     10    ... block RAM output register
//     11  update the best bid or the best ask
//     12  end of the request? Compare with the last answer and publish
//
// The input register in front of stage 1 is the 13th cycle of the latency.
`default_nettype none

module top_of_book #(
    parameter HI_W  = 6,            // 2^HI_W leaf words per side
    parameter LO_W  = 6,            // 2^LO_W levels per leaf word
    parameter QTY_W = 32
) (
    input  wire                 clk,
    input  wire                 rst,        // synchronous. The memories are then cleared,
    output reg                  ready,      // and inputs are ignored until ready = 1.

    input  wire                 in_valid,
    input  wire                 in_ask,     // 0 = bid side, 1 = ask side
    input  wire                 in_add,     // 1 = add in_qty to the level, 0 = take it away
    input  wire [HI_W+LO_W-1:0] in_level,   // (price - lowest price) / tick size
    input  wire [QTY_W-1:0]     in_qty,
    input  wire                 in_last,    // last change of a request

    output reg                  out_valid,  // one pulse per change with in_last = 1
    output reg                  out_changed,// best bid or ask differs from the previous output
    output reg  [HI_W+LO_W-1:0] bid_level,
    output reg  [QTY_W-1:0]     bid_qty,    // 0 = no bids
    output reg  [HI_W+LO_W-1:0] ask_level,
    output reg  [QTY_W-1:0]     ask_qty,    // 0 = no asks

    output reg                  error       // a level went below 0 or overflowed. Stays 1
);                                          // until reset: the outputs can't be trusted.

    localparam LVL_W  = HI_W + LO_W;
    localparam ADDR_W = 1 + LVL_W;          // {side, key}
    localparam LEAF_N = 1 << LO_W;
    localparam SUM_N  = 1 << HI_W;

    // ---- Clearing the memories after reset, one address per cycle ----------
    reg [ADDR_W-1:0] clr_addr;
    wire             clearing = !ready;

    always @(posedge clk) begin
        if (rst) begin
            ready    <= 1'b0;
            clr_addr <= {ADDR_W{1'b0}};
        end else if (clearing) begin
            clr_addr <= clr_addr + 1'b1;
            if (&clr_addr) ready <= 1'b1;
        end
    end

    // ---- Valid bits: the only part of the pipeline that needs a reset ------
    reg [11:1] valid;
    always @(posedge clk) begin
        if (rst) valid <= 11'b0;
        else     valid <= {valid[10:1], in_valid && ready};
    end

    // ---- Stage 1: read the old quantity ------------------------------------
    reg [ADDR_W-1:0] s1_addr;
    reg [QTY_W-1:0]  s1_qty;
    reg              s1_add, s1_last;

    always @(posedge clk) begin
        s1_addr <= {in_ask, in_ask ? ~in_level : in_level};
        s1_qty  <= in_qty;
        s1_add  <= in_add;
        s1_last <= in_last;
    end

    // ---- Stage 2: wait for the block RAM -----------------------------------
    reg [QTY_W-1:0]  qty_a [0:(1<<ADDR_W)-1];
    reg [QTY_W-1:0]  s2_old, s2_qty;
    reg [ADDR_W-1:0] s2_addr;
    reg              s2_add, s2_last;

    always @(posedge clk) begin
        s2_old  <= qty_a[s1_addr];
        s2_addr <= s1_addr;
        s2_qty  <= s1_qty;
        s2_add  <= s1_add;
        s2_last <= s1_last;
    end

    // ---- Stage 3: compute the new quantity ---------------------------------
    // The three changes ahead of this one had not written qty_a yet when it was
    // read. If one of them is for the same level, its result is used instead
    // ("forwarding"); the newest one wins.
    reg [QTY_W-1:0]  s3_old, s3_qty;
    reg [ADDR_W-1:0] s3_addr;
    reg              s3_add, s3_last;

    reg [ADDR_W-1:0] s4_addr, s5_addr, s6_addr;
    reg [QTY_W-1:0]  s4_new,  s5_new,  s6_new;
    reg              s4_last, s5_last, s6_last, s4_bad;

    // The addresses are compared one stage early, while this change is in stage 2
    // and the others are one stage behind where they will be, so that stage 3 only
    // has to pick and add.
    reg              s3_hit4, s3_hit5, s3_hit6;
    wire [QTY_W-1:0] s3_now = s3_hit4 ? s4_new :
                              s3_hit5 ? s5_new :
                              s3_hit6 ? s6_new : s3_old;

    // One extra bit catches both overflow (add) and going below 0 (take away).
    wire [QTY_W:0] s3_result = s3_add ? {1'b0, s3_now} + {1'b0, s3_qty}
                                      : {1'b0, s3_now} - {1'b0, s3_qty};

    always @(posedge clk) begin
        s3_old  <= s2_old;
        s3_addr <= s2_addr;
        s3_qty  <= s2_qty;
        s3_add  <= s2_add;
        s3_last <= s2_last;
        s3_hit4 <= valid[3] && s3_addr == s2_addr;
        s3_hit5 <= valid[4] && s4_addr == s2_addr;
        s3_hit6 <= valid[5] && s5_addr == s2_addr;

        s4_new  <= s3_result[QTY_W-1:0];
        s4_addr <= s3_addr;
        s4_last <= s3_last;
        s4_bad  <= s3_result[QTY_W];

        if (rst)                     error <= 1'b0;
        else if (valid[4] && s4_bad) error <= 1'b1;
    end

    // ---- Stage 4: write the quantity, update the leaf word -----------------
    // leaf_a is small enough for memory made of lookup tables, which is read
    // without waiting for a clock. So read, change and write fit in one cycle
    // and the next change already sees the result: no forwarding needed.
    (* ram_style = "distributed" *) reg [LEAF_N-1:0] leaf_a [0:(1<<(HI_W+1))-1];

    wire [HI_W:0]     s4_word = s4_addr[ADDR_W-1:LO_W];                     // {side, leaf word}
    wire [LEAF_N-1:0] s4_bit  = {{(LEAF_N-1){1'b0}}, 1'b1} << s4_addr[LO_W-1:0];
    wire [LEAF_N-1:0] s4_leaf = (s4_new != 0) ? (leaf_a[s4_word] | s4_bit)
                                              : (leaf_a[s4_word] & ~s4_bit);
    reg  [LEAF_N-1:0] s5_leaf, s6_leaf;

    always @(posedge clk) begin
        if (clearing)      qty_a[clr_addr] <= {QTY_W{1'b0}};
        else if (valid[4]) qty_a[s4_addr]  <= s4_new;

        if (clearing)      leaf_a[clr_addr[ADDR_W-1:LO_W]] <= {LEAF_N{1'b0}};
        else if (valid[4]) leaf_a[s4_word]                 <= s4_leaf;

        s5_leaf <= s4_leaf;
        s5_addr <= s4_addr;
        s5_new  <= s4_new;
        s5_last <= s4_last;
    end

    // ---- Stage 5: update the summary ---------------------------------------
    reg  [SUM_N-1:0] summary_bid, summary_ask;
    reg  [SUM_N-1:0] s6_summary;

    wire             s5_ask  = s5_addr[ADDR_W-1];
    wire [SUM_N-1:0] s5_bit  = {{(SUM_N-1){1'b0}}, 1'b1} << s5_addr[LVL_W-1:LO_W];
    wire [SUM_N-1:0] s5_prev = s5_ask ? summary_ask : summary_bid;
    wire [SUM_N-1:0] s5_next = (s5_leaf != 0) ? (s5_prev | s5_bit) : (s5_prev & ~s5_bit);

    always @(posedge clk) begin
        if (rst) begin
            summary_bid <= {SUM_N{1'b0}};
            summary_ask <= {SUM_N{1'b0}};
        end else if (valid[5]) begin
            if (s5_ask) summary_ask <= s5_next;
            else        summary_bid <= s5_next;
        end
        s6_summary <= s5_next;
        s6_leaf    <= s5_leaf;
        s6_addr    <= s5_addr;
        s6_new     <= s5_new;
        s6_last    <= s5_last;
    end

    // ---- Stage 6: which leaf word holds the best level? --------------------
    (* ram_style = "distributed" *) reg [LEAF_N-1:0] leaf_b [0:(1<<(HI_W+1))-1];

    wire [HI_W-1:0]  s6_hi;
    msb_index #(.W(HI_W)) find_word (.word(s6_summary), .index(s6_hi));

    reg [HI_W-1:0]   s7_hi, s8_hi, s9_hi;
    reg              s7_any, s8_any, s9_any;    // 0 = this side of the book is empty
    reg [ADDR_W-1:0] s7_addr, s8_addr, s9_addr;
    reg [QTY_W-1:0]  s7_new,  s8_new,  s9_new;
    reg              s7_last, s8_last, s9_last;

    always @(posedge clk) begin
        if (clearing)      leaf_b[clr_addr[ADDR_W-1:LO_W]] <= {LEAF_N{1'b0}};
        else if (valid[6]) leaf_b[s6_addr[ADDR_W-1:LO_W]]  <= s6_leaf;

        s7_hi   <= s6_hi;
        s7_any  <= (s6_summary != 0);
        s7_addr <= s6_addr;
        s7_new  <= s6_new;
        s7_last <= s6_last;
    end

    // ---- Stages 7 and 8: read that word, find the best level in it ---------
    reg  [LEAF_N-1:0] s8_leaf;
    wire [LO_W-1:0]   s8_lo;
    reg  [LO_W-1:0]   s9_lo;
    msb_index #(.W(LO_W)) find_level (.word(s8_leaf), .index(s8_lo));

    always @(posedge clk) begin
        s8_leaf <= leaf_b[{s7_addr[ADDR_W-1], s7_hi}];
        s8_hi   <= s7_hi;
        s8_any  <= s7_any;
        s8_addr <= s7_addr;
        s8_new  <= s7_new;
        s8_last <= s7_last;

        s9_lo   <= s8_lo;
        s9_hi   <= s8_hi;
        s9_any  <= s8_any;
        s9_addr <= s8_addr;
        s9_new  <= s8_new;
        s9_last <= s8_last;
    end

    // ---- Stages 9 and 10: read the quantity of the best level --------------
    // Reading and writing one block RAM address in the same cycle gives different
    // results on different chips. That happens exactly when this change is for
    // the best level itself, and then its new quantity is already at hand.
    reg  [QTY_W-1:0]  qty_b [0:(1<<ADDR_W)-1];
    wire [ADDR_W-1:0] s9_best = {s9_addr[ADDR_W-1], s9_hi, s9_lo};

    reg [QTY_W-1:0]  s10_ram, s10_new, s11_ram, s11_new;
    reg [ADDR_W-1:0] s10_best, s11_best;
    reg              s10_own, s11_own;          // best level = the level just changed
    reg              s10_any, s11_any, s10_last, s11_last;

    always @(posedge clk) begin
        if (clearing)      qty_b[clr_addr] <= {QTY_W{1'b0}};
        else if (valid[9]) qty_b[s9_addr]  <= s9_new;

        s10_ram  <= qty_b[s9_best];
        s10_new  <= s9_new;
        s10_own  <= (s9_best == s9_addr);
        s10_best <= s9_best;
        s10_any  <= s9_any;
        s10_last <= s9_last;

        s11_ram  <= s10_ram;
        s11_new  <= s10_new;
        s11_own  <= s10_own;
        s11_best <= s10_best;
        s11_any  <= s10_any;
        s11_last <= s10_last;
    end

    // ---- Stage 11: the best bid and ask after this change ------------------
    // Only the side of the change can be different; the other one is kept.
    wire             s11_ask   = s11_best[ADDR_W-1];
    wire [LVL_W-1:0] s11_key   = s11_best[LVL_W-1:0];
    wire [LVL_W-1:0] s11_level = !s11_any ? {LVL_W{1'b0}} : s11_ask ? ~s11_key : s11_key;
    wire [QTY_W-1:0] s11_qty   = !s11_any ? {QTY_W{1'b0}} : s11_own ? s11_new : s11_ram;

    reg [LVL_W-1:0] now_bid_level, now_ask_level;
    reg [QTY_W-1:0] now_bid_qty,   now_ask_qty;
    reg             s12_publish;

    always @(posedge clk) begin
        if (rst) begin
            now_bid_level <= {LVL_W{1'b0}};
            now_ask_level <= {LVL_W{1'b0}};
            now_bid_qty   <= {QTY_W{1'b0}};
            now_ask_qty   <= {QTY_W{1'b0}};
            s12_publish   <= 1'b0;
        end else begin
            if (valid[11] && !s11_ask) begin
                now_bid_level <= s11_level;
                now_bid_qty   <= s11_qty;
            end
            if (valid[11] && s11_ask) begin
                now_ask_level <= s11_level;
                now_ask_qty   <= s11_qty;
            end
            s12_publish <= valid[11] && s11_last;
        end
    end

    // ---- Stage 12: publish at the end of a request -------------------------
    // A request that trades and then rests changes several levels. The states in
    // between never existed in the C++ book, so they are not shown.
    always @(posedge clk) begin
        if (rst) begin
            out_valid   <= 1'b0;
            out_changed <= 1'b0;
            bid_level   <= {LVL_W{1'b0}};
            bid_qty     <= {QTY_W{1'b0}};
            ask_level   <= {LVL_W{1'b0}};
            ask_qty     <= {QTY_W{1'b0}};
        end else begin
            out_valid   <= s12_publish;
            out_changed <= s12_publish && ({now_bid_level, now_bid_qty, now_ask_level, now_ask_qty} !=
                                           {bid_level, bid_qty, ask_level, ask_qty});
            if (s12_publish) begin
                bid_level <= now_bid_level;
                bid_qty   <= now_bid_qty;
                ask_level <= now_ask_level;
                ask_qty   <= now_ask_qty;
            end
        end
    end
endmodule

`default_nettype wire
