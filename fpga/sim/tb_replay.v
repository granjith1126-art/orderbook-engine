// tb_replay.v - runs the level changes of a C++ engine run through the hardware.
//
// Reads the file written by obe_fpga_feed, sends one change per clock cycle, and
// writes every new best bid and ask as CSV, in the same form as the TOP lines of
// obe_replay's market data. fpga/run.sh compares the two files.
//
//   vvp tb +in=changes.txt +out=top.csv
`timescale 1ns / 1ps
`default_nettype none

module tb_replay;
    localparam LVL_W = 12, QTY_W = 32;

    reg clk = 0;
    always #1 clk = ~clk;

    reg              rst = 1, in_valid = 0, in_ask = 0, in_add = 0, in_last = 0;
    reg  [LVL_W-1:0] in_level = 0;
    reg  [QTY_W-1:0] in_qty = 0;
    wire             ready, out_valid, out_changed, error;
    wire [LVL_W-1:0] bid_level, ask_level;
    wire [QTY_W-1:0] bid_qty, ask_qty;

    top_of_book dut (
        .clk(clk), .rst(rst), .ready(ready),
        .in_valid(in_valid), .in_ask(in_ask), .in_add(in_add), .in_level(in_level),
        .in_qty(in_qty), .in_last(in_last),
        .out_valid(out_valid), .out_changed(out_changed),
        .bid_level(bid_level), .bid_qty(bid_qty), .ask_level(ask_level), .ask_qty(ask_qty),
        .error(error));

    reg [8*256-1:0] in_name, out_name;
    integer in_file, out_file, fields, changes, updates;
    reg [63:0] lowest, tick, bid_price, ask_price;   // level -> price, from the file's first line
    reg        f_ask, f_add, f_last;
    reg [LVL_W-1:0] f_level;
    reg [QTY_W-1:0] f_qty;

    // Outputs are read, and inputs changed, on the falling edge.
    always @(negedge clk) if (out_valid && out_changed) begin
        bid_price = bid_qty == 0 ? 0 : lowest + bid_level * tick;
        ask_price = ask_qty == 0 ? 0 : lowest + ask_level * tick;
        $fdisplay(out_file, "%0d,%0d,%0d,%0d", bid_price, bid_qty, ask_price, ask_qty);
        updates = updates + 1;
    end

    initial begin
        changes = 0; updates = 0;
        if (!$value$plusargs("in=%s", in_name) || !$value$plusargs("out=%s", out_name)) begin
            $display("usage: vvp tb +in=changes.txt +out=top.csv");
            $finish_and_return(1);
        end
        in_file  = $fopen(in_name, "r");
        out_file = $fopen(out_name, "w");
        if (in_file == 0 || out_file == 0) begin
            $display("cannot open the files");
            $finish_and_return(1);
        end
        if ($fscanf(in_file, "%d %d\n", lowest, tick) != 2) begin
            $display("bad first line");
            $finish_and_return(1);
        end

        @(negedge clk) rst = 0;
        while (!ready) @(negedge clk);

        fields = $fscanf(in_file, "%d %d %d %d %d\n", f_ask, f_add, f_level, f_qty, f_last);
        while (fields == 5) begin
            in_valid = 1;
            in_ask = f_ask; in_add = f_add; in_level = f_level; in_qty = f_qty; in_last = f_last;
            changes = changes + 1;
            @(negedge clk);
            fields = $fscanf(in_file, "%d %d %d %d %d\n", f_ask, f_add, f_level, f_qty, f_last);
        end
        in_valid = 0;
        repeat (20) @(negedge clk);   // let the pipeline run empty
        $fclose(out_file);

        if (!$feof(in_file)) begin
            $display("FAIL: change %0d in the file is not valid", changes + 1);
            $finish_and_return(1);
        end
        if (error) begin
            $display("FAIL: the hardware reported a quantity below 0 or an overflow");
            $finish_and_return(1);
        end
        $display("%0d level changes in %0d clock cycles, %0d new best prices or quantities", changes, changes, updates);
        $finish(0);
    end
endmodule

`default_nettype wire
