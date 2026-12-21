/* verilator lint_off UNUSEDSIGNAL */
/* verilator lint_off UNUSEDPARAM */

module top_csr #(
    parameter int ADDR_WIDTH = 8 
    // AXI-lite is byte addressed so 8 bits covers 64 regs
)(
    input logic clk,
    input logic rst_n,

    // AW - Write Address
    input logic[ADDR_WIDTH-1:0] s_axi_awaddr,
    input logic s_axi_awvalid,
    output logic s_axi_awready,

    // W - Write data channel
    input logic[31:0] s_axi_wdata,
    input logic[3:0] s_axi_wstrb, // 1 bit per byte of the 32b wdata - byte enable (write the byte if bit=1)
    input logic s_axi_wvalid,
    output logic s_axi_wready,

    // B - Write response channel
    output logic[1:0] s_axi_bresp,
    output logic s_axi_bvalid,
    input logic s_axi_bready,

    // AR - Read address channel
    input logic[ADDR_WIDTH-1:0] s_axi_araddr,
    input logic s_axi_arvalid,
    output logic s_axi_arready,

    // R - Read data channel
    output logic[31:0] s_axi_rdata,
    output logic[1:0] s_axi_rresp,
    output logic s_axi_rvalid,
    input logic s_axi_rready,

    // Cfg output to trade_signal and order_book
    output logic cfg_armed,
    output logic cfg_side,
    output logic[31:0] cfg_trigger_price,
    output logic[31:0] cfg_order_shares,
    output logic[31:0] cfg_spread_max,
    output logic[31:0] cfg_size_min,
    output logic[15:0] cfg_stock_locate,

    // Status in from pipeline
    input logic[31:0] best_bid_price,
    input logic[31:0] best_ask_price,
    input logic[31:0] best_bid_shares,
    input logic[31:0] best_ask_shares,
    input logic[31:0] spread,
    input logic[31:0] fire_count,
    input logic[31:0] packet_count,
    input logic[31:0] gap_count,
    input logic[31:0] miss_count,
    input logic[31:0] overflow_count,
    input logic[31:0] level_collision_count,
    input logic[31:0] fire_latency_cycles,
    input logic[31:0] fire_latency_min,
    input logic[31:0] fire_latency_max,
    input logic[31:0] packet_latency_cycles,
    input logic[7:0] trading_state,
    input logic nasdaq_op_halted,
    input logic symbol_trading,
    input logic book_ok,
    input logic book_clearing,
    input logic book_from_open,
    input logic gap_detected, // 1 cycle pulse from the deframer, trips the kill switch
    input logic frame_error, // 1 cycle pulse from the deframer or parser, trips the kill switch
    input logic[31:0] dup_count,
    input logic[31:0] msg_error_count,
    input logic order_fire // 1 cycle pulse from trade_signal
);

    // register map
    localparam logic[5:0] REG_CONTROL = 6'h00; // RW; ([0]=armed) ([1]=side(1=buy)) ([2]=R; disarmed by a sequence gap)
    localparam logic[5:0] REG_TRIGGER_PRICE = 6'h01; // RW; fire when market hits this
    localparam logic[5:0] REG_ORDER_SHARES = 6'h02; // RW; size of preloaded order
    localparam logic[5:0] REG_SPREAD_MAX = 6'h03; // RW; max spread
    localparam logic[5:0] REG_SIZE_MIN = 6'h04; // RW; require this much resting size
    localparam logic[5:0] REG_STOCK_LOCATE = 6'h05; // RW; what symbol
    localparam logic[5:0] REG_BEST_BID_PRICE = 6'h08; // R;
    localparam logic[5:0] REG_BEST_BID_SHARES = 6'h09; // R;
    localparam logic[5:0] REG_BEST_ASK_PRICE = 6'h0A; // R;
    localparam logic[5:0] REG_BEST_ASK_SHARES = 6'h0B; // R;
    localparam logic[5:0] REG_SPREAD = 6'h0C; // R;
    localparam logic[5:0] REG_FIRE_COUNT = 6'h0D; // R; orders released
    localparam logic[5:0] REG_PACKET_COUNT = 6'h0E; // R; packets deframed
    localparam logic[5:0] REG_GAP_COUNT = 6'h0F; // R; msgs lost to gaps
    localparam logic[5:0] REG_MISS_COUNT = 6'h10; // R; E/D for an unknown order
    localparam logic[5:0] REG_OVERFLOW_COUNT = 6'h11; // R; L3 bucket full when trying to insert
    localparam logic[5:0] REG_LEVEL_COLLISION = 6'h12; // R; prices the ladder couldn't hold (2 on 1 slot, or not a whole penny)
    localparam logic[5:0] REG_FIRE_LATENCY = 6'h13; // R; cycles, most recent fire
    localparam logic[5:0] REG_LATENCY_MIN = 6'h14; // R; cycles, best latency we got
    localparam logic[5:0] REG_LATENCY_MAX = 6'h15; // R; cycles, worst latency we got
    localparam logic[5:0] REG_PACKET_LATENCY = 6'h16; // R; cycles, packet from start to fire
    localparam logic[5:0] REG_SYMBOL_STATE = 6'h17; // R; [7:0]=last H state ('T'/'H'/'P'/'Q', 0 = no H yet) [8]=Nasdaq op halt [9]=allowed to trade
    // REG_CONTROL [3]=R; disarmed by a fire
    // REG_CONTROL [4]=R; disarmed by a packet or msg whose framing broke
    localparam logic[5:0] REG_DUP_COUNT = 6'h18; // R; packets dropped as repeats
    localparam logic[5:0] REG_MSG_ERROR_COUNT = 6'h19; // R; msgs dropped because their type or length didn't match
    // REG_SYMBOL_STATE [10]=book ok (saw the open and hasn't lost an order since) [11]=book clearing [12]=saw the open
    localparam logic[1:0] RESP_OKAY = 2'b00; // response code (tell master whether it worked)

    logic[5:0] write_index;
    logic[5:0] read_index;
    assign write_index = s_axi_awaddr[7:2]; // drop byte-select bits
    assign read_index = s_axi_araddr[7:2]; // drop byte-select bits

    /*
    write path - remember A/AW are independent (master can send addr whenever relative to data)
    */

    logic aw_held;
    logic w_held;
    logic[5:0] aw_index;
    logic[31:0] w_data;

    // accept when we arent holding one
    assign s_axi_awready = !aw_held;
    assign s_axi_wready = !w_held;
    // both = good to go so commit
    logic write_commit;
    assign write_commit = aw_held && w_held;

    // HI = the kill switch got tripped by a sequence gap (not by software), stays until software re-arms
    logic gap_tripped;

    // HI = the last disarm came from a fire. one-shot until there's a risk gate: without fills coming back from the
    // exchange we can't tell new liquidity from liquidity we already went after, so the same order never goes out twice
    logic fire_tripped;

    // HI = disarmed by broken framing. a cut packet's lost msgs only show as a gap once another packet comes,
    // and a msg the parser threw out never does
    logic frame_tripped;

    always_ff @(posedge clk) begin
        if (!rst_n) begin
            aw_held <= '0;
            w_held <= '0;
            aw_index <= '0;
            w_data <= '0;
            s_axi_bvalid <= '0;

            cfg_armed <= '0;
            cfg_side <= '0;
            cfg_trigger_price <= '0;
            cfg_order_shares <= '0;
            cfg_spread_max <= '0;
            cfg_size_min <= '0;
            cfg_stock_locate <= '0;
            gap_tripped <= '0;
            fire_tripped <= '0;
            frame_tripped <= '0;
        end
        else begin
            if (s_axi_awvalid && s_axi_awready) begin
                aw_held <= 1'b1;
                aw_index <= write_index;
            end 
            if (s_axi_wvalid && s_axi_wready) begin
                w_held <= 1'b1;
                w_data <= s_axi_wdata;
            end
            if (write_commit && !s_axi_bvalid) begin
                case (aw_index)
                    REG_CONTROL: begin
                        cfg_armed <= w_data[0];
                        cfg_side <= w_data[1];
                        if (w_data[0]) begin
                            gap_tripped <= '0; // re-arming = software saying the book is good to trade on again
                            fire_tripped <= '0;
                            frame_tripped <= '0;
                        end
                    end
                    REG_TRIGGER_PRICE: begin
                        cfg_trigger_price <= w_data;
                    end
                    REG_ORDER_SHARES: begin
                        cfg_order_shares <= w_data;
                    end
                    REG_SPREAD_MAX: begin
                        cfg_spread_max <= w_data;
                    end
                    REG_SIZE_MIN: begin
                        cfg_size_min <= w_data;
                    end
                    REG_STOCK_LOCATE: begin
                        cfg_stock_locate <= w_data[15:0];
                        // the trigger price was picked for the old symbol, so it can't stay live on the new one
                        if (w_data[15:0] != cfg_stock_locate) begin
                            cfg_armed <= '0;
                        end
                    end
                    default: ;
                endcase

                aw_held <= '0;
                w_held <= '0;
                s_axi_bvalid <= 1'b1;
            end
            if (s_axi_bvalid && s_axi_bready) begin // response accepted
                s_axi_bvalid <= '0;
            end

            // a sequence gap trips the kill switch
            // the lost msgs could've been anything for our symbol (an H 'H', a cancel of the top order, ...),
            // so the book can't be trusted until software looks at it and re-arms
            // a gap in the same cycle as a re-arm still wins
            if (gap_detected) begin
                cfg_armed <= '0;
                gap_tripped <= 1'b1;
            end
            if (frame_error) begin
                cfg_armed <= '0;
                frame_tripped <= 1'b1;
            end
            // after the write commit so a fire in the same cycle as a re-arm still wins
            if (order_fire) begin
                cfg_armed <= '0;
                fire_tripped <= 1'b1;
            end
        end
    end
    assign s_axi_bresp = RESP_OKAY;

    /*
    read path - AR arrives, look up val, drive R
    */

    logic[5:0] ar_index;
    assign s_axi_arready = !s_axi_rvalid; // accept read addr when not holding a resp

    always_ff @(posedge clk) begin
        if (!rst_n) begin
            ar_index <= '0;
            s_axi_rvalid <= '0;
            s_axi_rdata <= '0;
        end
        else begin
            if (s_axi_arvalid && s_axi_arready) begin
                ar_index <= read_index;
                case (read_index)
                    REG_CONTROL: begin
                        s_axi_rdata <= {27'd0, frame_tripped, fire_tripped, gap_tripped, cfg_side, cfg_armed};
                    end
                    REG_TRIGGER_PRICE: begin
                        s_axi_rdata <= cfg_trigger_price;
                    end
                    REG_ORDER_SHARES: begin
                        s_axi_rdata <= cfg_order_shares;
                    end
                    REG_SPREAD_MAX: begin
                        s_axi_rdata <= cfg_spread_max;
                    end
                    REG_SIZE_MIN: begin
                        s_axi_rdata <= cfg_size_min;
                    end
                    REG_STOCK_LOCATE: begin
                        s_axi_rdata <= {16'd0, cfg_stock_locate};
                    end
                    REG_BEST_BID_PRICE: begin
                        s_axi_rdata <= best_bid_price;
                    end
                    REG_BEST_ASK_PRICE: begin
                        s_axi_rdata <= best_ask_price;
                    end
                    REG_BEST_BID_SHARES: begin
                        s_axi_rdata <= best_bid_shares;
                    end
                    REG_BEST_ASK_SHARES: begin
                        s_axi_rdata <= best_ask_shares;
                    end
                    REG_SPREAD: begin
                        s_axi_rdata <= spread;
                    end
                    REG_FIRE_COUNT: begin
                        s_axi_rdata <= fire_count;
                    end
                    REG_PACKET_COUNT: begin
                        s_axi_rdata <= packet_count;
                    end
                    REG_GAP_COUNT: begin
                        s_axi_rdata <= gap_count;
                    end
                    REG_MISS_COUNT: begin
                        s_axi_rdata <= miss_count;
                    end
                    REG_OVERFLOW_COUNT: begin
                        s_axi_rdata <= overflow_count;
                    end
                    REG_LEVEL_COLLISION: begin
                        s_axi_rdata <= level_collision_count;
                    end
                    REG_FIRE_LATENCY: begin
                        s_axi_rdata <= fire_latency_cycles;
                    end
                    REG_LATENCY_MIN: begin
                        s_axi_rdata <= fire_latency_min;
                    end
                    REG_LATENCY_MAX: begin
                        s_axi_rdata <= fire_latency_max;
                    end
                    REG_PACKET_LATENCY: begin
                        s_axi_rdata <= packet_latency_cycles;
                    end
                    REG_DUP_COUNT: begin
                        s_axi_rdata <= dup_count;
                    end
                    REG_MSG_ERROR_COUNT: begin
                        s_axi_rdata <= msg_error_count;
                    end
                    REG_SYMBOL_STATE: begin
                        s_axi_rdata <= {19'd0, book_from_open, book_clearing, book_ok, symbol_trading, nasdaq_op_halted, trading_state};
                    end
                    default: begin
                        s_axi_rdata <= '0;
                    end
                endcase
                s_axi_rvalid <= 1'b1;
            end
            if (s_axi_rvalid && s_axi_rready) begin // data accepted
                s_axi_rvalid <= '0;
            end
        end
    end
    assign s_axi_rresp = RESP_OKAY;

`ifdef SIM
    assert property(
        @(posedge clk) disable iff (!rst_n)
        (s_axi_rvalid && !s_axi_rready) |=> $stable(s_axi_rdata)
    ) else $error("rdata altered while pending read");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        (s_axi_bvalid && !s_axi_bready) |=> s_axi_bvalid
    ) else $error("bvalid dropped too early (not accepted by master)");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        $rose(cfg_armed) |-> $past(write_commit)
    ) else $error("armed without a write");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        (s_axi_rvalid && !s_axi_rready) |=> s_axi_rvalid
    ) else $error("rvalid dropped too early (not accepted by master)");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        gap_detected |=> !cfg_armed
    ) else $error("sequence gap didn't trip the kill switch");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |=> !cfg_armed
    ) else $error("a fire didn't disarm");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        frame_error |=> !cfg_armed
    ) else $error("broken framing didn't disarm");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        !$stable(cfg_stock_locate) |-> !cfg_armed
    ) else $error("still armed after a symbol change");
    // config only changes when software writes it (armed can also drop on a gap or a fire)
    assert property(
        @(posedge clk) disable iff (!rst_n)
        $rose(cfg_armed) |-> $past(write_commit && aw_index == REG_CONTROL && w_data[0])
    ) else $error("armed by something other than a control write");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        ($stable(cfg_trigger_price) || $past(write_commit && aw_index == REG_TRIGGER_PRICE))
        && ($stable(cfg_order_shares) || $past(write_commit && aw_index == REG_ORDER_SHARES))
        && ($stable(cfg_spread_max) || $past(write_commit && aw_index == REG_SPREAD_MAX))
        && ($stable(cfg_size_min) || $past(write_commit && aw_index == REG_SIZE_MIN))
        && ($stable(cfg_stock_locate) || $past(write_commit && aw_index == REG_STOCK_LOCATE))
        && ($stable(cfg_side) || $past(write_commit && aw_index == REG_CONTROL))
    ) else $error("a cfg register changed without a write to it");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        $rose(s_axi_bvalid) |-> $past(write_commit)
    ) else $error("write response without both address and data");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        $rose(s_axi_rvalid) |-> $past(s_axi_arvalid && s_axi_arready)
    ) else $error("read data without a read address");
`endif

endmodule
