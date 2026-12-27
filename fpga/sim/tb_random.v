// tb_random.v - random changes, checked against a simple model of the book.
//
// The model is an array of quantities per side; the best level is found by
// looping over it. After every request the hardware must give the same answer,
// exactly LATENCY cycles after the request's last change.
//
// The book is made tiny (32 levels per side) on purpose. Then changes to the same
// level constantly follow each other in the pipeline, and sides often become
// empty, which is where mistakes hide.
//
//   iverilog -g2005 -o tb fpga/rtl/*.v fpga/sim/tb_random.v && vvp tb +seed=1
`timescale 1ns / 1ps
`default_nettype none

module tb_random;
    localparam HI_W = 2, LO_W = 3, QTY_W = 12;
    localparam LVL_W = HI_W + LO_W, N = 1 << LVL_W;
    localparam LATENCY = 13;

    reg clk = 0;
    always #1 clk = ~clk;

    reg              rst = 1, in_valid = 0, in_ask = 0, in_add = 0, in_last = 0;
    reg  [LVL_W-1:0] in_level = 0;
    reg  [QTY_W-1:0] in_qty = 0;
    wire             ready, out_valid, out_changed, error;
    wire [LVL_W-1:0] bid_level, ask_level;
    wire [QTY_W-1:0] bid_qty, ask_qty;

    top_of_book #(.HI_W(HI_W), .LO_W(LO_W), .QTY_W(QTY_W)) dut (
        .clk(clk), .rst(rst), .ready(ready),
        .in_valid(in_valid), .in_ask(in_ask), .in_add(in_add), .in_level(in_level),
        .in_qty(in_qty), .in_last(in_last),
        .out_valid(out_valid), .out_changed(out_changed),
        .bid_level(bid_level), .bid_qty(bid_qty), .ask_level(ask_level), .ask_qty(ask_qty),
        .error(error));

    localparam OUT_W = 2 * (LVL_W + QTY_W);
    integer           model [0:2*N-1];       // bids, then asks
    reg [OUT_W-1:0]   best, last_best;       // what the model says now / said at the last request
    reg [LATENCY-1:0] due;                   // bit i: an answer is due in i + 1 cycles
    reg [OUT_W:0]     expected [0:LATENCY-1];// {changed, best}, moving along with `due`

    integer first_seed, seed, count, sent, checked, resets, round, i, mode, at, center, room;

    function integer rnd(input integer n);   // uniform in 0..n-1
        rnd = $unsigned($random(seed)) % n;
    endfunction

    task find_best;
        integer l;
        begin
            best = 0;
            for (l = 0; l < N; l = l + 1)
                if (model[l] != 0) best[OUT_W-1 -: LVL_W+QTY_W] = {l[LVL_W-1:0], model[l][QTY_W-1:0]};
            for (l = N - 1; l >= 0; l = l - 1)
                if (model[N+l] != 0) best[LVL_W+QTY_W-1:0] = {l[LVL_W-1:0], model[N+l][QTY_W-1:0]};
        end
    endtask

    task fail(input [8*40-1:0] why);
        begin
            $display("FAIL (seed %0d, after %0d changes): %0s", first_seed, sent, why);
            $display("  got      bid %0d @ %0d, ask %0d @ %0d, changed %b", bid_qty, bid_level, ask_qty, ask_level, out_changed);
            $display("  expected {changed, bid level, qty, ask level, qty} = %b", expected[0]);
            $finish_and_return(1);
        end
    endtask

    // One clock cycle: outputs are checked and inputs changed on the falling
    // edge, halfway between the rising edges the hardware works on.
    task step;
        begin
            @(negedge clk);
            if (out_valid !== due[0]) fail(due[0] ? "no answer when one was due" : "unexpected answer");
            if (due[0]) begin
                if ({out_changed, bid_level, bid_qty, ask_level, ask_qty} !== expected[0]) fail("wrong answer");
                checked = checked + 1;
            end
            if (error !== 1'b0) fail("error flag set");
            due = due >> 1;
            for (i = 0; i < LATENCY - 1; i = i + 1) expected[i] = expected[i+1];
            in_valid = 0;
        end
    endtask

    task reset_book;
        begin
            @(negedge clk);
            rst = 1; in_valid = 0;
            @(negedge clk);
            rst = 0; due = 0; last_best = 0;
            for (i = 0; i < 2 * N; i = i + 1) model[i] = 0;
            // Inputs must be ignored while the memories are being cleared.
            while (!ready) begin
                in_valid = 1; in_ask = rnd(2); in_add = 1; in_level = rnd(N); in_qty = 5; in_last = 1;
                @(negedge clk);
                if (out_valid) fail("answer while clearing");
            end
            in_valid = 0;
            resets = resets + 1;
        end
    endtask

    // mode 0: any level. 1: a few neighbouring levels. 2: one level, both sides.
    task random_change;
        begin
            in_valid = 1;
            in_ask   = rnd(2);
            in_level = mode == 0 ? rnd(N) : mode == 1 ? (center + rnd(4)) % N : center;
            in_last  = rnd(3) != 0;
            at       = in_ask * N + in_level;
            room     = (1 << QTY_W) - 1 - model[at];
            in_add   = model[at] == 0 || (room != 0 && rnd(5) < 2);  // mostly takes away: levels empty often
            if (in_add) in_qty = rnd(20) == 0 ? room : 1 + rnd(room < 100 ? room : 100);
            else        in_qty = rnd(2) ? model[at] : 1 + rnd(model[at]);
            model[at] = in_add ? model[at] + in_qty : model[at] - in_qty;
            sent = sent + 1;
            if (in_last) begin
                find_best;
                due[LATENCY-1]      = 1;
                expected[LATENCY-1] = {best != last_best, best};
                last_best           = best;
            end
        end
    endtask

    // The next falling edge after LATENCY rising edges is when an answer shows, so
    // `due` is shifted once per step and the answer is looked for at bit 0.
    initial begin
        if (!$value$plusargs("seed=%d", first_seed)) first_seed = 1;
        seed = first_seed;   // $random changes it
        if (!$value$plusargs("count=%d", count)) count = 300000;
        sent = 0; checked = 0; resets = 0; round = 0; due = 0;
        while (sent < count) begin
            // A reset now and then, with changes still in the pipeline.
            if (round % 20 == 0) reset_book;
            round  = round + 1;
            mode   = rnd(3);
            center = rnd(N);
            repeat (500) begin
                step;
                if (rnd(100) < (round % 2 ? 100 : 60)) random_change;  // full speed, or with gaps
            end
        end
        repeat (LATENCY + 1) step;

        // Taking away more than is there must raise the error flag.
        reset_book;
        in_valid = 1; in_ask = 0; in_add = 0; in_level = 3; in_qty = 1; in_last = 0;
        @(negedge clk);
        in_valid = 0;
        repeat (LATENCY) @(negedge clk);
        if (error !== 1'b1) fail("error flag not set");

        $display("PASS: %0d changes, %0d answers checked, %0d resets", sent, checked, resets);
        $finish(0);
    end
endmodule

`default_nettype wire
