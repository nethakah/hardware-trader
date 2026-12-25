/* verilator lint_off UNUSEDSIGNAL */
/* verilator lint_off UNUSEDPARAM */

// the registers software reads and writes over AXI-Lite: settings, the arm bit (kill switch) and status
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
    input logic[3:0] s_axi_wstrb, // byte enables, a byte only gets written if its bit is 1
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

    // Settings in use, to trade_signal, risk_gate and order_book
    output logic cfg_armed,
    output logic cfg_side,
    output logic[31:0] cfg_trigger_price,
    output logic[31:0] cfg_order_shares,
    output logic[31:0] cfg_spread_max,
    output logic[31:0] cfg_size_min,
    output logic[15:0] cfg_stock_locate,
    // limits, to risk_gate
    output logic signed[31:0] cfg_position,
    output logic[31:0] cfg_max_position,
    output logic[31:0] cfg_max_shares,
    output logic[31:0] cfg_price_band,
    output logic[31:0] cfg_min_gap,
    output logic[31:0] cfg_max_orders,
    output logic[31:0] cfg_window,
    output logic cfg_load, // 1 cycle pulse with the first cycle of new settings
    output logic cfg_new_position, // with cfg_load, software wrote the position since the last commit
    output logic restart, // 1 cycle pulse: drop the old session and its book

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
    input logic session_error, // 1 cycle pulse from the deframer, trips the kill switch
    input logic order_fire, // 1 cycle pulse, an order went out
    input logic order_blocked, // 1 cycle pulse from risk_gate, trips the kill switch
    input logic[31:0] blocked_count,
    input logic[7:0] block_reason,
    input logic[32:0] sent_buys,
    input logic[32:0] sent_sells
);

    // register map
    localparam logic[5:0] REG_CONTROL = 6'h00; // RW; [0]=armed [1]=R; side in use (1=buy), disarmed by [2]=a gap [3]=a fire [4]=broken framing [5]=another session [6]=risk_gate blocked an order (write 1 to clear)
    localparam logic[5:0] REG_TRIGGER_PRICE = 6'h01; // RW; fire when market hits this
    localparam logic[5:0] REG_ORDER_SHARES = 6'h02; // RW; size of preloaded order
    localparam logic[5:0] REG_SPREAD_MAX = 6'h03; // RW; max spread
    localparam logic[5:0] REG_SIZE_MIN = 6'h04; // RW; require this much resting size
    localparam logic[5:0] REG_STOCK_LOCATE = 6'h05; // RW; what symbol
    localparam logic[5:0] REG_SIDE = 6'h06; // RW; [0]=1 is buy
    localparam logic[5:0] REG_COMMIT = 6'h07; // W; [0]=1 puts every setting in use at once (the limits too), and disarms
    // status, 6'h08 to 6'h19 and 6'h23 to 6'h26: what it was at the last REG_SNAPSHOT write
    localparam logic[5:0] REG_BEST_BID_PRICE = 6'h08; // R;
    localparam logic[5:0] REG_BEST_BID_SHARES = 6'h09; // R;
    localparam logic[5:0] REG_BEST_ASK_PRICE = 6'h0A; // R;
    localparam logic[5:0] REG_BEST_ASK_SHARES = 6'h0B; // R;
    localparam logic[5:0] REG_SPREAD = 6'h0C; // R;
    localparam logic[5:0] REG_FIRE_COUNT = 6'h0D; // R; orders released
    localparam logic[5:0] REG_PACKET_COUNT = 6'h0E; // R; packets deframed
    localparam logic[5:0] REG_GAP_COUNT = 6'h0F; // R; msgs lost to gaps
    localparam logic[5:0] REG_MISS_COUNT = 6'h10; // R; msgs for an order we don't have, or for more shares than it has left
    localparam logic[5:0] REG_OVERFLOW_COUNT = 6'h11; // R; L3 bucket full when trying to insert
    localparam logic[5:0] REG_LEVEL_COLLISION = 6'h12; // R; prices the ladder couldn't hold (2 on 1 slot, or not a whole penny)
    localparam logic[5:0] REG_FIRE_LATENCY = 6'h13; // R; cycles, most recent fire
    localparam logic[5:0] REG_LATENCY_MIN = 6'h14; // R; cycles, best latency we got
    localparam logic[5:0] REG_LATENCY_MAX = 6'h15; // R; cycles, worst latency we got
    localparam logic[5:0] REG_PACKET_LATENCY = 6'h16; // R; cycles, packet from start to fire
    localparam logic[5:0] REG_SYMBOL_STATE = 6'h17; // R; [7:0]=last H state ('T'/'H'/'P'/'Q', 0 = no H yet) [8]=Nasdaq op halt [9]=allowed to trade [10]=book ok [11]=book clearing [12]=saw the open
    localparam logic[5:0] REG_DUP_COUNT = 6'h18; // R; packets dropped as repeats
    localparam logic[5:0] REG_MSG_ERROR_COUNT = 6'h19; // R; msgs dropped because their type or length didn't match
    localparam logic[5:0] REG_RESTART = 6'h1A; // W; [0]=1 forgets the session, wipes the book and disarms
    localparam logic[5:0] REG_SNAPSHOT = 6'h1B; // W; [0]=1 copies every status register at once, so they're all from the same moment
    // risk limits, all 0 after a reset, and any order gets blocked until they're set
    localparam logic[5:0] REG_POSITION = 6'h1C; // RW; shares we really have (signed). writing it also says everything sent before is settled
    localparam logic[5:0] REG_MAX_POSITION = 6'h1D; // RW; most shares, long or short
    localparam logic[5:0] REG_MAX_SHARES = 6'h1E; // RW; biggest single order
    localparam logic[5:0] REG_PRICE_BAND = 6'h1F; // RW; how far past the market our price can be
    localparam logic[5:0] REG_MIN_GAP = 6'h20; // RW; cycles between orders
    localparam logic[5:0] REG_MAX_ORDERS = 6'h21; // RW; per window
    localparam logic[5:0] REG_WINDOW = 6'h22; // RW; cycles, 0 = the window never ends
    localparam logic[5:0] REG_BLOCKED_COUNT = 6'h23; // R; orders risk_gate stopped
    localparam logic[5:0] REG_BLOCK_REASON = 6'h24; // R; what the last one failed: [0]=disarmed [1]=halt or bad book [2]=size [3]=price [4]=position [5]=gap [6]=too many [7]=settings just changed
    localparam logic[5:0] REG_SENT_BUYS = 6'h25; // R; shares sent since the position was last written
    localparam logic[5:0] REG_SENT_SELLS = 6'h26; // R;
    localparam logic[1:0] RESP_OKAY = 2'b00;

    logic[5:0] write_index;
    logic[5:0] read_index;
    assign write_index = s_axi_awaddr[7:2]; // drop byte-select bits
    assign read_index = s_axi_araddr[7:2];

    /*
    write path - address and data come in either order, so hold each one until both are here
    */

    logic aw_held;
    logic w_held;
    logic[5:0] aw_index;
    logic[31:0] w_data;
    logic[3:0] w_strb;

    assign s_axi_awready = !aw_held;
    assign s_axi_wready = !w_held;
    logic write_commit;
    assign write_commit = aw_held && w_held;

    // settings take several writes, so they wait here until REG_COMMIT copies them all to cfg_* on 1 edge
    // (otherwise it could fire with the new size at the old price)
    logic shadow_side;
    logic[31:0] shadow_trigger_price;
    logic[31:0] shadow_order_shares;
    logic[31:0] shadow_spread_max;
    logic[31:0] shadow_size_min;
    logic[15:0] shadow_stock_locate;
    logic[31:0] shadow_position;
    logic[31:0] shadow_max_position;
    logic[31:0] shadow_max_shares;
    logic[31:0] shadow_price_band;
    logic[31:0] shadow_min_gap;
    logic[31:0] shadow_max_orders;
    logic[31:0] shadow_window;
    logic position_written; // a commit without it keeps counting what's been sent

    // the bytes wstrb marks come from the write, the rest keep what they had
    function automatic logic[31:0] merge_bytes(
        input logic[31:0] old_data,
        input logic[31:0] new_data,
        input logic[3:0] strb
    );
        for (int i = 0; i < 4; i++) begin
            merge_bytes[8*i +: 8] = strb[i] ? new_data[8*i +: 8] : old_data[8*i +: 8];
        end
    endfunction

    // software reads 1 register at a time while the market moves, so it could see a bid and an ask that were never there together
    // same idea as the settings, just going out: copy them all on 1 edge, then read the copy
    logic[REG_SENT_SELLS:REG_BEST_BID_PRICE][31:0] status_now;
    logic[REG_SENT_SELLS:REG_BEST_BID_PRICE][31:0] status_held;
    assign status_now[REG_BEST_BID_PRICE] = best_bid_price;
    assign status_now[REG_BEST_BID_SHARES] = best_bid_shares;
    assign status_now[REG_BEST_ASK_PRICE] = best_ask_price;
    assign status_now[REG_BEST_ASK_SHARES] = best_ask_shares;
    assign status_now[REG_SPREAD] = spread;
    assign status_now[REG_FIRE_COUNT] = fire_count;
    assign status_now[REG_PACKET_COUNT] = packet_count;
    assign status_now[REG_GAP_COUNT] = gap_count;
    assign status_now[REG_MISS_COUNT] = miss_count;
    assign status_now[REG_OVERFLOW_COUNT] = overflow_count;
    assign status_now[REG_LEVEL_COLLISION] = level_collision_count;
    assign status_now[REG_FIRE_LATENCY] = fire_latency_cycles;
    assign status_now[REG_LATENCY_MIN] = fire_latency_min;
    assign status_now[REG_LATENCY_MAX] = fire_latency_max;
    assign status_now[REG_PACKET_LATENCY] = packet_latency_cycles;
    assign status_now[REG_SYMBOL_STATE] = {19'd0, book_from_open, book_clearing, book_ok, symbol_trading, nasdaq_op_halted, trading_state};
    assign status_now[REG_DUP_COUNT] = dup_count;
    assign status_now[REG_MSG_ERROR_COUNT] = msg_error_count;
    assign status_now[REG_WINDOW:REG_RESTART] = '0; // these addresses aren't status
    assign status_now[REG_BLOCKED_COUNT] = blocked_count;
    assign status_now[REG_BLOCK_REASON] = {24'd0, block_reason};
    assign status_now[REG_SENT_BUYS] = sent_buys[31:0];
    assign status_now[REG_SENT_SELLS] = sent_sells[31:0];

    // why we got disarmed. it can't arm while any of these is up, and arming doesn't clear them
    // (it used to, so one that landed right before the arm write got wiped without software seeing it)
    // software goes: clear, look at the counts, arm. anything after the look blocks the arm
    logic gap_tripped;

    // 1 fire per arm until there's an order tracker: with no fills coming back, we can't tell new shares from ones we already went after
    logic fire_tripped;

    // msgs lost to broken framing may never show up as a gap
    logic frame_tripped;

    // the feed restarted, so our book is the old session's
    logic session_tripped;

    // an order that wasn't safe got this far, so the algorithm or its settings are wrong
    logic risk_tripped;

    logic tripped;
    assign tripped = gap_tripped || fire_tripped || frame_tripped || session_tripped || risk_tripped;

    always_ff @(posedge clk) begin
        if (!rst_n) begin
            aw_held <= '0;
            w_held <= '0;
            aw_index <= '0;
            w_data <= '0;
            w_strb <= '0;
            s_axi_bvalid <= '0;

            cfg_armed <= '0;
            cfg_side <= '0;
            cfg_trigger_price <= '0;
            cfg_order_shares <= '0;
            cfg_spread_max <= '0;
            cfg_size_min <= '0;
            cfg_stock_locate <= '0;
            cfg_position <= '0;
            cfg_max_position <= '0;
            cfg_max_shares <= '0;
            cfg_price_band <= '0;
            cfg_min_gap <= '0;
            cfg_max_orders <= '0;
            cfg_window <= '0;
            cfg_load <= '0;
            cfg_new_position <= '0;
            shadow_side <= '0;
            shadow_trigger_price <= '0;
            shadow_order_shares <= '0;
            shadow_spread_max <= '0;
            shadow_size_min <= '0;
            shadow_stock_locate <= '0;
            shadow_position <= '0;
            shadow_max_position <= '0;
            shadow_max_shares <= '0;
            shadow_price_band <= '0;
            shadow_min_gap <= '0;
            shadow_max_orders <= '0;
            shadow_window <= '0;
            position_written <= '0;
            gap_tripped <= '0;
            fire_tripped <= '0;
            frame_tripped <= '0;
            session_tripped <= '0;
            risk_tripped <= '0;
            restart <= '0;
            status_held <= '0;
        end
        else begin
            restart <= '0; // pulse
            cfg_load <= '0;
            cfg_new_position <= '0;
            if (s_axi_awvalid && s_axi_awready) begin
                aw_held <= 1'b1;
                aw_index <= write_index;
            end 
            if (s_axi_wvalid && s_axi_wready) begin
                w_held <= 1'b1;
                w_data <= s_axi_wdata;
                w_strb <= s_axi_wstrb;
            end
            if (write_commit && !s_axi_bvalid) begin
                case (aw_index)
                    REG_CONTROL: begin
                        if (w_strb[0]) begin
                            // tripped is from before this write, so 1 write can't clear and arm
                            cfg_armed <= w_data[0] && !tripped;
                            gap_tripped <= gap_tripped && !w_data[2];
                            fire_tripped <= fire_tripped && !w_data[3];
                            frame_tripped <= frame_tripped && !w_data[4];
                            session_tripped <= session_tripped && !w_data[5];
                            risk_tripped <= risk_tripped && !w_data[6];
                        end
                    end
                    REG_TRIGGER_PRICE: begin
                        shadow_trigger_price <= merge_bytes(shadow_trigger_price, w_data, w_strb);
                    end
                    REG_ORDER_SHARES: begin
                        shadow_order_shares <= merge_bytes(shadow_order_shares, w_data, w_strb);
                    end
                    REG_SPREAD_MAX: begin
                        shadow_spread_max <= merge_bytes(shadow_spread_max, w_data, w_strb);
                    end
                    REG_SIZE_MIN: begin
                        shadow_size_min <= merge_bytes(shadow_size_min, w_data, w_strb);
                    end
                    REG_STOCK_LOCATE: begin
                        shadow_stock_locate <= 16'(merge_bytes({16'd0, shadow_stock_locate}, w_data, w_strb));
                    end
                    REG_SIDE: begin
                        if (w_strb[0]) begin
                            shadow_side <= w_data[0];
                        end
                    end
                    REG_POSITION: begin
                        shadow_position <= merge_bytes(shadow_position, w_data, w_strb);
                        if (w_strb != '0) begin
                            position_written <= 1'b1;
                        end
                    end
                    REG_MAX_POSITION: begin
                        shadow_max_position <= merge_bytes(shadow_max_position, w_data, w_strb);
                    end
                    REG_MAX_SHARES: begin
                        shadow_max_shares <= merge_bytes(shadow_max_shares, w_data, w_strb);
                    end
                    REG_PRICE_BAND: begin
                        shadow_price_band <= merge_bytes(shadow_price_band, w_data, w_strb);
                    end
                    REG_MIN_GAP: begin
                        shadow_min_gap <= merge_bytes(shadow_min_gap, w_data, w_strb);
                    end
                    REG_MAX_ORDERS: begin
                        shadow_max_orders <= merge_bytes(shadow_max_orders, w_data, w_strb);
                    end
                    REG_WINDOW: begin
                        shadow_window <= merge_bytes(shadow_window, w_data, w_strb);
                    end
                    REG_COMMIT: begin
                        if (w_strb[0] && w_data[0]) begin
                            cfg_side <= shadow_side;
                            cfg_trigger_price <= shadow_trigger_price;
                            cfg_order_shares <= shadow_order_shares;
                            cfg_spread_max <= shadow_spread_max;
                            cfg_size_min <= shadow_size_min;
                            cfg_stock_locate <= shadow_stock_locate;
                            cfg_position <= shadow_position;
                            cfg_max_position <= shadow_max_position;
                            cfg_max_shares <= shadow_max_shares;
                            cfg_price_band <= shadow_price_band;
                            cfg_min_gap <= shadow_min_gap;
                            cfg_max_orders <= shadow_max_orders;
                            cfg_window <= shadow_window;
                            cfg_load <= 1'b1;
                            cfg_new_position <= position_written;
                            position_written <= '0;
                            cfg_armed <= '0; // software reads them back, then arms
                        end
                    end
                    REG_RESTART: begin
                        if (w_strb[0] && w_data[0]) begin
                            restart <= 1'b1;
                            cfg_armed <= '0;
                        end
                    end
                    REG_SNAPSHOT: begin
                        if (w_strb[0] && w_data[0]) begin
                            status_held <= status_now;
                        end
                    end
                    default: ;
                endcase

                aw_held <= '0;
                w_held <= '0;
                s_axi_bvalid <= 1'b1;
            end
            if (s_axi_bvalid && s_axi_bready) begin
                s_axi_bvalid <= '0;
            end

            // after the write, so these win over a re-arm in the same cycle
            if (gap_detected) begin
                cfg_armed <= '0;
                gap_tripped <= 1'b1;
            end
            if (frame_error) begin
                cfg_armed <= '0;
                frame_tripped <= 1'b1;
            end
            if (session_error) begin
                cfg_armed <= '0;
                session_tripped <= 1'b1;
            end
            if (order_blocked) begin
                cfg_armed <= '0;
                risk_tripped <= 1'b1;
            end
            if (order_fire) begin
                cfg_armed <= '0;
                fire_tripped <= 1'b1;
            end
        end
    end
    assign s_axi_bresp = RESP_OKAY;

    /*
    read path
    */

    logic[5:0] ar_index;
    assign s_axi_arready = !s_axi_rvalid;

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
                        s_axi_rdata <= {25'd0, risk_tripped, session_tripped, frame_tripped, fire_tripped, gap_tripped, cfg_side, cfg_armed};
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
                    REG_SIDE: begin
                        s_axi_rdata <= {31'd0, cfg_side};
                    end
                    REG_POSITION: begin
                        s_axi_rdata <= cfg_position;
                    end
                    REG_MAX_POSITION: begin
                        s_axi_rdata <= cfg_max_position;
                    end
                    REG_MAX_SHARES: begin
                        s_axi_rdata <= cfg_max_shares;
                    end
                    REG_PRICE_BAND: begin
                        s_axi_rdata <= cfg_price_band;
                    end
                    REG_MIN_GAP: begin
                        s_axi_rdata <= cfg_min_gap;
                    end
                    REG_MAX_ORDERS: begin
                        s_axi_rdata <= cfg_max_orders;
                    end
                    REG_WINDOW: begin
                        s_axi_rdata <= cfg_window;
                    end
                    default: begin
                        s_axi_rdata <= (read_index >= REG_BEST_BID_PRICE && read_index <= REG_SENT_SELLS) ? status_held[read_index] : '0;
                    end
                endcase
                s_axi_rvalid <= 1'b1;
            end
            if (s_axi_rvalid && s_axi_rready) begin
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
        session_error |=> !cfg_armed
    ) else $error("a packet from another session didn't disarm");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_blocked |=> !cfg_armed
    ) else $error("a blocked order didn't disarm");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        restart |-> !cfg_armed && $past(write_commit)
    ) else $error("restarted without a write, or stayed armed through it");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        !$stable(cfg_stock_locate) |-> !cfg_armed
    ) else $error("still armed after a symbol change");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        cfg_armed |-> !tripped
    ) else $error("armed over a trip software hasn't cleared");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        $rose(cfg_armed) |-> $past(write_commit && aw_index == REG_CONTROL && w_data[0])
    ) else $error("armed by something other than a control write");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        $past(rst_n) && !$stable({cfg_side, cfg_trigger_price, cfg_order_shares, cfg_spread_max, cfg_size_min, cfg_stock_locate,
            cfg_position, cfg_max_position, cfg_max_shares, cfg_price_band, cfg_min_gap, cfg_max_orders, cfg_window})
        |-> $past(write_commit && aw_index == REG_COMMIT && w_data[0]) && !cfg_armed && cfg_load
    ) else $error("a setting changed without a commit, or stayed armed through one");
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
