/* verilator lint_off UNUSEDSIGNAL */
/* verilator lint_off UNUSEDPARAM */

// moves data from one clock to another without losing any
// each side has to know the other's pointer to tell full or empty, so pointers cross over in gray code through 2 flops
module async_fifo #(
    parameter int DATA_WIDTH = 8,
    parameter int DEPTH = 16

)(
    // write
    input logic w_clk,
    input logic w_rst_n,
    input logic w_enbl,
    input logic[DATA_WIDTH-1:0] w_data,
    output logic full,
    
    // read
    input logic r_clk,
    input logic r_rst_n,
    input logic r_enbl,
    output logic[DATA_WIDTH-1:0] r_data,
    output logic empty
);
    localparam int ADDR_WIDTH = $clog2(DEPTH);

    // gray code only changes 1 bit at the wrap if the depth is a power of 2, and full below needs ADDR_WIDTH >= 2
    if ((DEPTH & (DEPTH - 1)) != 0 || DEPTH < 4) begin : g_bad_depth
        $error("async_fifo DEPTH has to be a power of 2 and at least 4");
    end

    logic[DATA_WIDTH-1:0] mem[DEPTH];

    // binary for counting and addressing
    logic[ADDR_WIDTH:0] w_ptr_bnry;
    logic[ADDR_WIDTH:0] r_ptr_bnry;

    // gray copies cross to the other clock (only 1 bit changes per step)
    logic[ADDR_WIDTH:0] w_ptr_gray;
    logic[ADDR_WIDTH:0] r_ptr_gray;

    // puts each q1/q2 pair next to each other on the chip, or the wire between them eats the settling time (bug-13)
    (* ASYNC_REG = "TRUE" *) logic[ADDR_WIDTH:0] r_ptr_gray_q1;
    (* ASYNC_REG = "TRUE" *) logic[ADDR_WIDTH:0] r_ptr_gray_q2;
    (* ASYNC_REG = "TRUE" *) logic[ADDR_WIDTH:0] w_ptr_gray_q1;
    (* ASYNC_REG = "TRUE" *) logic[ADDR_WIDTH:0] w_ptr_gray_q2;

    logic[ADDR_WIDTH:0] w_ptr_bnry_next;
    logic[ADDR_WIDTH:0] r_ptr_bnry_next;

    logic do_write;
    logic do_read;

    /****************** 
    WRITING SIDE (w_clk) 
    ******************/
    
    assign do_write = w_enbl && !full;
    assign w_ptr_bnry_next = do_write ? (w_ptr_bnry+1) : w_ptr_bnry; 

    always_ff @(posedge w_clk) begin
        if (do_write) begin
            mem[w_ptr_bnry[ADDR_WIDTH-1:0]] <= w_data;
        end
    end

    always_ff @(posedge w_clk) begin
    // both come from *_next, so they always match
        if (!w_rst_n) begin
            w_ptr_bnry <= '0;
            w_ptr_gray <= '0;
        end else begin  
            w_ptr_bnry <= w_ptr_bnry_next;
            w_ptr_gray <= (w_ptr_bnry_next >> 1) ^ w_ptr_bnry_next;
        end
    end

    // read pointer into the write clock: 2 flops, so a metastable bit gets a full clock to settle
    always_ff @(posedge w_clk) begin
        if (!w_rst_n) begin
            r_ptr_gray_q1 <= '0;
            r_ptr_gray_q2 <= '0;
        end else begin
            r_ptr_gray_q1 <= r_ptr_gray;
            r_ptr_gray_q2 <= r_ptr_gray_q1;
        end
    end

    // full: w is exactly 1 lap ahead of r (same slot, other lap)
    // in gray code that's r with its top 2 bits flipped
    logic[ADDR_WIDTH:0] r_ptr_gray_lapped;
    assign r_ptr_gray_lapped = {~r_ptr_gray_q2[ADDR_WIDTH:ADDR_WIDTH-1],
                                r_ptr_gray_q2[ADDR_WIDTH-2:0]};
    assign full = (w_ptr_gray == r_ptr_gray_lapped);

    /****************** 
    READING SIDE (r_clk), same idea as the write side
    ******************/ 

    assign do_read = r_enbl && !empty;
    assign r_ptr_bnry_next = do_read ? (r_ptr_bnry+1) : r_ptr_bnry; 

    // async read out of LUTRAM, so the first word is there before r_enbl (FWFT, see build_logs/journal.md)
    // the top pointer bit is the lap, so it doesn't index
    assign r_data = mem[r_ptr_bnry[ADDR_WIDTH-1:0]];

    always_ff @(posedge r_clk) begin
        if (!r_rst_n) begin
            r_ptr_bnry <= '0;
            r_ptr_gray <= '0;
        end else begin
            r_ptr_bnry <= r_ptr_bnry_next;
            r_ptr_gray <= (r_ptr_bnry_next >> 1) ^ r_ptr_bnry_next;
        end
    end

    // write pointer into the read clock
    always_ff @(posedge r_clk) begin
        if (!r_rst_n) begin
            w_ptr_gray_q1 <= '0;
            w_ptr_gray_q2 <= '0;
        end else begin
            w_ptr_gray_q1 <= w_ptr_gray;
            w_ptr_gray_q2 <= w_ptr_gray_q1;
        end
    end

    // empty: same slot, same lap
    assign empty = (r_ptr_gray == w_ptr_gray_q2);

    `ifdef SIM
        assert property(
            @(posedge w_clk) disable iff (!w_rst_n)
            !(full && empty)
        ) else $error("empty and full at the same time");
        assert property(
            @(posedge w_clk) disable iff (!w_rst_n)
            (full && w_enbl) |-> !do_write
        ) else $error("wrote while full");
        assert property(
            @(posedge r_clk) disable iff (!r_rst_n)
            (empty && r_enbl) |-> !do_read
        ) else $error("read while empty");

        // more than 1 bit at once and the other side could catch a mix of 2 values
        assert property(
            @(posedge w_clk) disable iff (!w_rst_n)
            $countones(w_ptr_gray ^ $past(w_ptr_gray)) <= 1
        ) else $error("write gray pointer moved more than 1 bit in a clock");
        assert property(
            @(posedge r_clk) disable iff (!r_rst_n)
            $countones(r_ptr_gray ^ $past(r_ptr_gray)) <= 1
        ) else $error("read gray pointer moved more than 1 bit in a clock");
        assert property(
            @(posedge w_clk) disable iff (!w_rst_n)
            w_ptr_gray == ((w_ptr_bnry >> 1) ^ w_ptr_bnry)
        ) else $error("write gray pointer isn't the gray code of the binary one");
        assert property(
            @(posedge r_clk) disable iff (!r_rst_n)
            r_ptr_gray == ((r_ptr_bnry >> 1) ^ r_ptr_bnry)
        ) else $error("read gray pointer isn't the gray code of the binary one");
        // reads the other clock's pointer directly, so sim only
        assert property(
            @(posedge w_clk) disable iff (!w_rst_n || !r_rst_n)
            (ADDR_WIDTH+1)'(w_ptr_bnry - r_ptr_bnry) <= (ADDR_WIDTH+1)'(DEPTH)
        ) else $error("FIFO holds more than DEPTH entries");
        assert property(
            @(posedge r_clk) disable iff (!r_rst_n)
            (!empty && !r_enbl) |=> $stable(r_data)
        ) else $error("FIFO head changed without a read");
    `endif

endmodule
