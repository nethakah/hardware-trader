/* verilator lint_off UNUSEDSIGNAL */
/* verilator lint_off UNUSEDPARAM */

// fires the preloaded order when a book update meets every condition
// 1 fire per arm, since top_csr disarms on a fire
module trade_signal
    import msg_pkg::*;
(
    input logic clk,
    input logic rst_n,

    // orderbook
    input logic[31:0] best_bid_price,
    input logic[31:0] best_bid_shares,
    input logic[31:0] best_ask_price,
    input logic[31:0] best_ask_shares,
    input logic book_valid, // pulse
    input logic[31:0] msg_ingress_cycle, // stamps of the msg behind book_valid
    input logic[31:0] msg_packet_cycle,
    input logic symbol_trading, // from H/h: 0 = halted, paused, or no H seen yet (never fire)
    input logic book_ok, // 0 = it lost an order or missed the open, so its top could be wrong (never fire)

    // settings in use, from top_csr
    input logic cfg_armed, // 1=go, 0=killswitch
    input logic cfg_side, // buy=1 or sell=0
    input logic[31:0] cfg_trigger_price, // at this price or better
    input logic[31:0] cfg_order_shares, // size of preloaded order (0 = never fire)
    input logic[31:0] cfg_spread_max, // widest ask - bid to trade into
    input logic[31:0] cfg_size_min, // need at least this many at the top

    // the order going out
    output logic order_fire, // pulse
    output logic order_side,
    output logic[31:0] order_price,
    output logic[31:0] order_shares,
    output logic[31:0] order_ingress_cycle, // stamps of the msg that fired, for the latency timers
    output logic[31:0] order_packet_cycle,

    // status
    output logic[31:0] spread,
    output logic[31:0] fire_count
);


// both sides exist and the bid is under the ask (if it isn't, the book is wrong)
logic market_valid;
always_comb begin
    if (best_bid_price == '0 || best_ask_price == 32'hFFFFFFFF || best_bid_price >= best_ask_price) begin
        market_valid = '0;
    end
    else begin
        market_valid = 1'b1;
    end
end 

// buying takes the ask, selling takes the bid
logic price_ok;
always_comb begin
    if (cfg_side) begin // buy
        price_ok = (best_ask_price <= cfg_trigger_price);
    end 
    else begin // sell
        price_ok = (best_bid_price >= cfg_trigger_price);
    end 
end

// enough shares on the side we'd take
logic size_ok;
always_comb begin
    if (cfg_side) begin // buy
        size_ok = (best_ask_shares >= cfg_size_min);
    end 
    else begin // sell
        size_ok = (best_bid_shares >= cfg_size_min);
    end
end

logic spread_ok;
always_comb begin
    if (market_valid) begin
        spread = best_ask_price - best_bid_price;
    end
    else begin
        spread = 32'hFFFFFFFF;
    end 

    spread_ok = (spread <= cfg_spread_max);
end

// anything uncertain is a no
logic conditions_ok;
always_comb begin
    // the order size is 0 after a reset, so 0 means software never set it
    if (!cfg_armed || !symbol_trading || !book_ok || !market_valid || !price_ok || !size_ok || !spread_ok || cfg_order_shares == '0) begin
        conditions_ok = '0;
    end 
    else begin
        conditions_ok = 1'b1;
    end
end

// the disarm lands a cycle after a fire, so !order_fire blocks a book update right behind it
logic can_fire;
assign can_fire = conditions_ok && !order_fire;

// the order is already loaded, so firing only copies it out
// checked and copied on the same edge, so new settings can't land in the middle
always_ff @(posedge clk) begin
    if (!rst_n) begin
        order_price <= '0;
        order_shares <= '0;
        order_side <= '0;
        order_fire <= '0;
        fire_count <= '0;
        order_ingress_cycle <= '0;
        order_packet_cycle <= '0;
    end
    else begin
        order_fire <= '0; // pulse
        if (book_valid && can_fire) begin
            order_fire <= 1'b1;
            order_side <= cfg_side;
            
            // our limit goes out even when the market is better
            order_price <= cfg_trigger_price;
            order_shares <= cfg_order_shares;
            order_ingress_cycle <= msg_ingress_cycle;
            order_packet_cycle <= msg_packet_cycle;
            fire_count <= fire_count + 32'd1;
        end
    end
end

`ifdef SIM

    // an assert and not an assume, or a formal tool would never try a crossed book
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> $past(best_ask_price > best_bid_price)
    ) else $error("fired on a crossed or locked market");

    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |=> !order_fire
    )
    else $error("order_fire held for >1 cycle");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> $past(cfg_armed)
    )   
    else $error("order_fire occurred while disarmed");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> $past(symbol_trading)
    )
    else $error("fired into a halted symbol (or one with no H yet)");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> $past(book_ok)
    )
    else $error("fired on a book that lost an order");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> $past(market_valid)
    )
    else $error("fired on invalid market");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> $past(book_valid)
    )
    else $error("fired without book update");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> (order_shares == $past(cfg_order_shares))
    )
    else $error("order size doesn't match preloaded value");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> (order_price == $past(cfg_trigger_price))
    )
    else $error("order price doesn't match preloaded value");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> (fire_count == $past(fire_count) + 32'd1)
    )
    else $error("fire_count didn't increment on order_fire");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        ($past(rst_n) && fire_count != $past(fire_count)) |-> order_fire
    )
    else $error("fire_count incremented without a fire");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> $past(price_ok && size_ok && spread_ok)
    )
    else $error("fired with a price, size or spread condition false");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> (order_shares != '0)
    )
    else $error("fired an order for 0 shares");
`endif

endmodule
