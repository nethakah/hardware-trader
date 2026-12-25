/* verilator lint_off UNUSEDSIGNAL */
/* verilator lint_off UNUSEDPARAM */

// the whole pipeline: DMA bytes -> async FIFO -> deframer -> parser -> order book -> trade_signal -> risk_gate
// top_csr is how software talks to it, and the latency timers live here
module top
    import msg_pkg::*;
(
    // ingress clock domain - at PS's AXI-HP interface clock
    input logic dma_clk,
    input logic dma_rst_n,

    // axi4-stream slave - raw MoldUDP64 packet bytes from DMA
    input logic[7:0] s_axis_tdata,
    input logic s_axis_tvalid,
    input logic s_axis_tlast,
    output logic s_axis_tready,

    // core clock domain - PL
    input logic core_clk,
    input logic core_rst_n,

    // axi4-lite slave to be W/R by PS
    input logic[7:0] s_axi_awaddr,
    input logic s_axi_awvalid,
    output logic s_axi_awready,

    input logic[31:0] s_axi_wdata,
    input logic[3:0] s_axi_wstrb,
    input logic s_axi_wvalid,
    output logic s_axi_wready,

    output logic[1:0] s_axi_bresp,
    output logic s_axi_bvalid,
    input logic s_axi_bready,

    input logic[7:0] s_axi_araddr,
    input logic s_axi_arvalid,
    output logic s_axi_arready,

    output logic[31:0] s_axi_rdata,
    output logic[1:0] s_axi_rresp,
    output logic s_axi_rvalid,
    input logic s_axi_rready,

    // fired/loaded order
    output logic order_fire,
    output logic order_side,
    output logic[31:0] order_price,
    output logic[31:0] order_shares,

    // status (software reads this over axi4-lite)
    output logic[31:0] best_bid_price,
    output logic[31:0] best_ask_price,
    output logic[31:0] best_bid_shares,
    output logic[31:0] best_ask_shares,
    output logic[31:0] spread,
    output logic[31:0] fire_count,
    output logic[63:0] sequence_num,
    output logic gap_detected,
    output logic[31:0] gap_count,
    output logic[31:0] packet_count,
    output logic packet_error,
    output logic[31:0] overflow_count,
    output logic[31:0] miss_count,
    output logic[31:0] level_collision_count,
    output logic symbol_trading
);
    localparam int INGRESS_WIDTH = 9; // 8 tdata + 1 tlast
    localparam int INGRESS_DEPTH = 16; // enough depth for CDC not buffering (log-17)

    // csr to pipeline
    logic cfg_armed;
    logic cfg_side;
    logic[31:0] cfg_trigger_price;
    logic[31:0] cfg_order_shares;
    logic[15:0] cfg_stock_locate;
    logic[31:0] cfg_spread_max;
    logic[31:0] cfg_size_min;
    logic signed[31:0] cfg_position;
    logic[31:0] cfg_max_position;
    logic[31:0] cfg_max_shares;
    logic[31:0] cfg_price_band;
    logic[31:0] cfg_min_gap;
    logic[31:0] cfg_max_orders;
    logic[31:0] cfg_window;
    logic cfg_load;
    logic cfg_new_position;
    logic restart;

    // fifo to deframer (core_clk domain)
    logic[INGRESS_WIDTH-1:0] fifo_data;
    logic fifo_read;
    logic fifo_empty;
    logic fifo_full;

    logic[7:0] deframer_in_tdata;
    logic deframer_in_tlast;
    logic deframer_in_tvalid;
    logic deframer_in_tready;

    // deframer to parser
    logic[7:0] deframer_tdata;
    logic deframer_tvalid;
    logic deframer_tlast;
    logic[63:0] deframer_tuser;
    logic[31:0] msg_ingress_cycle;
    logic[31:0] msg_packet_cycle;
    logic deframer_frame_error;
    logic session_error;
    logic[31:0] dup_count;
    logic parser_msg_error;
    logic[31:0] msg_error_count;
    logic deframer_tready;

    // parser to orderbook
    msg_t parser_tdata;
    logic parser_tvalid;
    logic parser_tready;

    // orderbook to signal
    logic[31:0] book_bid_price;
    logic[31:0] book_ask_price;
    logic[31:0] book_bid_shares;
    logic[31:0] book_ask_shares;
    logic book_valid;
    logic[7:0] trading_state;
    logic nasdaq_op_halted;
    logic book_ok;
    logic book_clearing;
    logic book_from_open;

    // signal to risk gate
    logic signal_fire;
    logic signal_side;
    logic[31:0] signal_price;
    logic[31:0] signal_shares;
    logic[31:0] signal_count;
    logic order_blocked;
    logic[31:0] blocked_count;
    logic[7:0] block_reason;
    logic[32:0] sent_buys;
    logic[32:0] sent_sells;

    // latency timers
    logic[31:0] cycle_count; // 1 tick per core_clk
    logic[31:0] order_ingress_cycle; // cycle_count when the last byte of the msg that fired arrived
    logic[31:0] order_packet_cycle; // cycle_count when the first byte of that msg's packet arrived
    logic[31:0] fire_latency_cycles; // cycles from the last byte of the msg that fired to the fire
    logic[31:0] fire_latency_min;
    logic[31:0] fire_latency_max;
    // from the packet's first byte, so this is mostly how fast bytes arrive, not how deep the pipeline is
    logic[31:0] packet_latency_cycles;

    logic[31:0] curr_latency;
    assign curr_latency = cycle_count - order_ingress_cycle;

    always_ff @(posedge core_clk) begin
        if (!core_rst_n) begin
            cycle_count <= '0;
            fire_latency_cycles <= '0;
            fire_latency_min <= 32'hFFFFFFFF;
            fire_latency_max <= '0;
            packet_latency_cycles <= '0;
        end
        else begin
            cycle_count <= cycle_count + 32'd1;
            if (order_fire) begin
                fire_latency_cycles <= curr_latency;
                packet_latency_cycles <= cycle_count - order_packet_cycle;
                if (curr_latency > fire_latency_max) begin
                    fire_latency_max <= curr_latency;
                end
                if (curr_latency < fire_latency_min) begin
                    fire_latency_min <= curr_latency;
                end
            end
        end
    end


    /*
    AXI4-lite ctrl/status registers for software to write/read
    */
    top_csr u_csr(
        .clk(core_clk),
        .rst_n(core_rst_n),

        // in (from PS)
        .s_axi_awaddr(s_axi_awaddr),
        .s_axi_awvalid(s_axi_awvalid),
        .s_axi_wdata(s_axi_wdata),
        .s_axi_wstrb(s_axi_wstrb),
        .s_axi_wvalid(s_axi_wvalid),
        .s_axi_bready(s_axi_bready),
        .s_axi_araddr(s_axi_araddr),
        .s_axi_arvalid(s_axi_arvalid),
        .s_axi_rready(s_axi_rready),

        // out (to PS)
        .s_axi_awready(s_axi_awready),
        .s_axi_wready(s_axi_wready),
        .s_axi_bresp(s_axi_bresp),
        .s_axi_bvalid(s_axi_bvalid),
        .s_axi_arready(s_axi_arready),
        .s_axi_rdata(s_axi_rdata),
        .s_axi_rresp(s_axi_rresp),
        .s_axi_rvalid(s_axi_rvalid),

        // out (cfg to pipeline)
        .cfg_armed(cfg_armed),
        .cfg_side(cfg_side),
        .cfg_trigger_price(cfg_trigger_price),
        .cfg_order_shares(cfg_order_shares),
        .cfg_spread_max(cfg_spread_max),
        .cfg_size_min(cfg_size_min),
        .cfg_stock_locate(cfg_stock_locate),
        .cfg_position(cfg_position),
        .cfg_max_position(cfg_max_position),
        .cfg_max_shares(cfg_max_shares),
        .cfg_price_band(cfg_price_band),
        .cfg_min_gap(cfg_min_gap),
        .cfg_max_orders(cfg_max_orders),
        .cfg_window(cfg_window),
        .cfg_load(cfg_load),
        .cfg_new_position(cfg_new_position),
        .restart(restart),

        // in (status signals from pipeline)
        .best_bid_price(book_bid_price),
        .best_bid_shares(book_bid_shares),
        .best_ask_price(book_ask_price),
        .best_ask_shares(book_ask_shares),
        .spread(spread),
        .fire_count(fire_count),
        .packet_count(packet_count),
        .gap_count(gap_count),
        .miss_count(miss_count),
        .overflow_count(overflow_count),
        .level_collision_count(level_collision_count),
        .fire_latency_cycles(fire_latency_cycles),
        .fire_latency_min(fire_latency_min),
        .fire_latency_max(fire_latency_max),
        .packet_latency_cycles(packet_latency_cycles),
        .trading_state(trading_state),
        .nasdaq_op_halted(nasdaq_op_halted),
        .symbol_trading(symbol_trading),
        .book_ok(book_ok),
        .book_clearing(book_clearing),
        .book_from_open(book_from_open),
        .gap_detected(gap_detected),
        .frame_error(deframer_frame_error || parser_msg_error),
        .dup_count(dup_count),
        .msg_error_count(msg_error_count),
        .session_error(session_error),
        .order_fire(order_fire),
        .order_blocked(order_blocked),
        .blocked_count(blocked_count),
        .block_reason(block_reason),
        .sent_buys(sent_buys),
        .sent_sells(sent_sells)
    );

    /* 
    Async FIFO
    */
    async_fifo #(
        .DATA_WIDTH(INGRESS_WIDTH),
        .DEPTH(INGRESS_DEPTH)
    ) u_fifo(
        // in (write domain driven by DMA)
        .w_clk(dma_clk),
        .w_rst_n(dma_rst_n),
        .w_enbl(s_axis_tvalid && s_axis_tready),
        .w_data({s_axis_tlast, s_axis_tdata}), // pack tlast in MSB
        
        // out (to the DMA so it knows to pause)
        .full(fifo_full),

        // in (read domain driven by _top)
        .r_clk(core_clk),
        .r_rst_n(core_rst_n),
        .r_enbl(fifo_read),

        // out (to the deframer adapter below)
        .r_data(fifo_data),
        .empty(fifo_empty)
    );

    // backpressure to DMA
    assign s_axis_tready = !fifo_full;

    // FIFO to axi4-stream adapter
    assign deframer_in_tvalid = !fifo_empty;
    assign deframer_in_tdata = fifo_data[7:0];
    assign deframer_in_tlast = fifo_data[8];
    assign fifo_read = deframer_in_tvalid && deframer_in_tready;

    /*
    MoldUDP64 deframer
    */
    moldudp_deframer u_deframer(
        .clk(core_clk),
        .rst_n(core_rst_n),
        .restart(restart),

        // in (raw packet bytes from FIFO)
        .s_axis_tdata(deframer_in_tdata),
        .s_axis_tvalid(deframer_in_tvalid),
        .s_axis_tlast(deframer_in_tlast),
        .s_axis_tuser(cycle_count), // each byte is stamped with the cycle it arrived
        // out (backpressure to FIFO adapter)
        .s_axis_tready(deframer_in_tready),

        // out (ITCH bytes to parser)
        .m_axis_tdata(deframer_tdata),
        .m_axis_tvalid(deframer_tvalid),
        .m_axis_tlast(deframer_tlast),
        .m_axis_tuser(deframer_tuser),
        // in (backpressure from parser)
        .m_axis_tready(deframer_tready),

        // out (status ports for the software to read)
        .sequence_num(sequence_num),
        .gap_detected(gap_detected),
        .gap_count(gap_count),
        .packet_error(packet_error),
        .packet_count(packet_count),
        .frame_error(deframer_frame_error),
        .session_error(session_error),
        .dup_count(dup_count)
    );

    /*
    ITCH parser
    */
    itch_parser u_parser(
        .clk(core_clk),
        .rst_n(core_rst_n),
        .restart(restart),

        // in (itch bytes from deframer)
        .s_axis_tdata(deframer_tdata),
        .s_axis_tvalid(deframer_tvalid),
        .s_axis_tlast(deframer_tlast),
        .s_axis_tuser(deframer_tuser),
        // out (backpressure to deframer)
        .s_axis_tready(deframer_tready),

        // out (decoded msg to book)
        .m_axis_tdata(parser_tdata),
        .m_axis_tvalid(parser_tvalid),
        // in (backpressure from book)
        .m_axis_tready(parser_tready),

        .msg_error(parser_msg_error),
        .msg_error_count(msg_error_count)
    );

    /*
    Order book
    */
    order_book u_book(
        .clk(core_clk),
        .rst_n(core_rst_n),
        .restart(restart),

        // in (decoded msgs from parser)
        .cfg_stock_locate(cfg_stock_locate),
        .s_axis_tdata(parser_tdata),
        .s_axis_tvalid(parser_tvalid),
        // out (backpressure to parser)
        .s_axis_tready(parser_tready),

        // out (topofbook goes to signal stage and to software)
        .best_bid_price(book_bid_price),
        .best_ask_price(book_ask_price),
        .best_bid_shares(book_bid_shares),
        .best_ask_shares(book_ask_shares),
        .book_valid(book_valid),
        .msg_ingress_cycle(msg_ingress_cycle),
        .msg_packet_cycle(msg_packet_cycle),

        // out (whether the symbol can be traded, from H/h)
        .trading_state(trading_state),
        .nasdaq_op_halted(nasdaq_op_halted),
        .symbol_trading(symbol_trading),
        .book_ok(book_ok),
        .book_clearing(book_clearing),
        .book_from_open(book_from_open),

        // out (status/checks signals)
        .overflow_count(overflow_count),
        .miss_count(miss_count),
        .level_collision_count(level_collision_count)
    );

    // _top output ports assigned
    assign best_bid_price = book_bid_price;
    assign best_ask_price = book_ask_price;
    assign best_bid_shares = book_bid_shares;
    assign best_ask_shares = book_ask_shares;

    /*
    Trade Signal
    */
    trade_signal u_signal(
        .clk(core_clk),
        .rst_n(core_rst_n),

        // in (market state from orderbook)
        .best_bid_price(book_bid_price),
        .best_ask_price(book_ask_price),
        .best_bid_shares(book_bid_shares),
        .best_ask_shares(book_ask_shares),
        .book_valid(book_valid),
        .msg_ingress_cycle(msg_ingress_cycle),
        .msg_packet_cycle(msg_packet_cycle),
        .symbol_trading(symbol_trading),
        .book_ok(book_ok),

        // in (cfg order and gates from software)
        .cfg_armed(cfg_armed),
        .cfg_side(cfg_side),
        .cfg_trigger_price(cfg_trigger_price),
        .cfg_order_shares(cfg_order_shares),
        .cfg_spread_max(cfg_spread_max),
        .cfg_size_min(cfg_size_min),

        // out (fired order, still has to get through the risk gate)
        .order_fire(signal_fire),
        .order_side(signal_side),
        .order_price(signal_price),
        .order_shares(signal_shares),
        .order_ingress_cycle(order_ingress_cycle),
        .order_packet_cycle(order_packet_cycle),

        // out (status signals)
        .spread(spread),
        .fire_count(signal_count)
    );

    /*
    Risk gate
    */
    risk_gate u_risk(
        .clk(core_clk),
        .rst_n(core_rst_n),

        // in (order from the signal stage)
        .in_fire(signal_fire),
        .in_side(signal_side),
        .in_price(signal_price),
        .in_shares(signal_shares),

        // in (market state from orderbook)
        .best_bid_price(book_bid_price),
        .best_ask_price(book_ask_price),
        .symbol_trading(symbol_trading),
        .book_ok(book_ok),

        // in (limits from software)
        .cfg_armed(cfg_armed),
        .cfg_position(cfg_position),
        .cfg_max_position(cfg_max_position),
        .cfg_max_shares(cfg_max_shares),
        .cfg_price_band(cfg_price_band),
        .cfg_min_gap(cfg_min_gap),
        .cfg_max_orders(cfg_max_orders),
        .cfg_window(cfg_window),
        .cfg_load(cfg_load),
        .cfg_new_position(cfg_new_position),

        // out (the order that leaves)
        .out_fire(order_fire),
        .out_side(order_side),
        .out_price(order_price),
        .out_shares(order_shares),

        // out (status signals)
        .blocked(order_blocked),
        .sent_count(fire_count),
        .blocked_count(blocked_count),
        .block_reason(block_reason),
        .sent_buys(sent_buys),
        .sent_sells(sent_sells)
    );

    `ifdef SIM
        logic sva_fired_since_arm;
        always_ff @(posedge core_clk) begin
            if (!core_rst_n || $rose(cfg_armed)) begin
                sva_fired_since_arm <= '0;
            end
            else if (order_fire) begin
                sva_fired_since_arm <= 1'b1;
            end
        end
        assert property(
            @(posedge core_clk) disable iff (!core_rst_n)
            order_fire |-> !sva_fired_since_arm
        ) else $error("fired twice on 1 arm");
        assert property(
            @(posedge core_clk) disable iff (!core_rst_n)
            !signal_fire |-> (signal_count == fire_count + blocked_count)
        ) else $error("an order from trade_signal got lost");
        // as distances back from now, so it still holds when cycle_count wraps (every ~18 s)
        assert property(
            @(posedge core_clk) disable iff (!core_rst_n)
            order_fire |-> ((cycle_count - order_ingress_cycle) <= (cycle_count - order_packet_cycle))
        ) else $error("fired msg's packet started after the msg ended");
        assert property(
            @(posedge core_clk) disable iff (!core_rst_n)
            fifo_read |-> !fifo_empty
        ) else $error("read an empty FIFO");
    `endif
endmodule
