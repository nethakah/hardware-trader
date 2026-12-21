/* verilator lint_off UNUSEDSIGNAL */
/* verilator lint_off UNUSEDPARAM */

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
    input logic book_ok, // from the book: 0 = it lost an order or missed the open, so its top can't be trusted (never fire)

    // cfg_* configuration ports (to be written in software over AXI4-lite)
    input logic cfg_armed, // 1=go, 0=killswitch
    input logic cfg_side, // buy=1 or sell=0
    input logic[31:0] cfg_trigger_price, // at this price or better
    input logic[31:0] cfg_order_shares, // size of preloaded order
    input logic[31:0] cfg_spread_max, // only if market isn't messy (== ask - bid)
    input logic[31:0] cfg_size_min, // only if enough shares

    // preloaded order (push what we pull from cfg_* from software)
    output logic order_fire, // pulse
    output logic order_side,
    output logic[31:0] order_price,
    output logic[31:0] order_shares,
    output logic[31:0] order_ingress_cycle, // stamps of the msg that fired, for the latency timers
    output logic[31:0] order_packet_cycle,

    // status (readable over axi4-lite for software)
    output logic[31:0] spread,
    output logic[31:0] fire_count
);


// make sure there is actually a market right now (not at baseline values)
// a bid at or above the ask can't really be sitting there (it would've traded), so that's a wrong book, not a market
logic market_valid;
always_comb begin
    if (best_bid_price == '0 || best_ask_price == 32'hFFFFFFFF || best_bid_price >= best_ask_price) begin
        market_valid = '0;
    end
    else begin
        market_valid = 1'b1;
    end
end 

// has the market hit the price we wanted (inputted from software via cfg_*)
// buying = take the ask so we bring the ask down to our limit or below
// selling = take the bid so we bring the bid up to our limit or above
logic price_ok;
always_comb begin
    if (cfg_side) begin // buy
        price_ok = (best_ask_price <= cfg_trigger_price);
    end 
    else begin // sell
        price_ok = (best_bid_price >= cfg_trigger_price);
    end 
end

// is there sufficient size (shares) sitting to fill our buy/sell
logic size_ok;
always_comb begin
    if (cfg_side) begin // buy so check what is offered
        size_ok = (best_ask_shares >= cfg_size_min);
    end 
    else begin // sell so check what is bid for
        size_ok = (best_bid_shares >= cfg_size_min);
    end
end

// is the market stable enough to trade into (depends on spread)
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

// check all conditions met
// symbol_trading sits right next to the kill switch: both are hard NOs no matter what the market looks like
logic conditions_ok;
always_comb begin
    if (!cfg_armed || !symbol_trading || !book_ok || !market_valid || !price_ok || !size_ok || !spread_ok) begin
        conditions_ok = '0;
    end 
    else begin
        conditions_ok = 1'b1;
    end
end

// the CSR disarms on a fire, but that lands a cycle later, so a 2nd book update right behind a fire is blocked here
logic can_fire;
assign can_fire = conditions_ok && !order_fire;

// release preloaded order (NO COMPUTING JUST GRABBING FROM cfg_* at the right time)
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
        // fire when book updates, not continuously (works because book_valid is a pulse)
        if (book_valid && can_fire) begin
            order_fire <= 1'b1;
            order_side <= cfg_side;
            
            // willing to pay up to cfg_trigger_price with up to cfg_order_shares
            // if market is better, we dont change the order - we still use our limit price because we are willing to pay up to it
            order_price <= cfg_trigger_price;
            order_shares <= cfg_order_shares;
            order_ingress_cycle <= msg_ingress_cycle;
            order_packet_cycle <= msg_packet_cycle;
            fire_count <= fire_count + 32'd1;
        end
    end
end

// correctness assertions
`ifdef SIM

    // checked here instead of assumed about the book (an assume would hide the crossed case from a formal tool)
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> $past(best_ask_price > best_bid_price)
    ) else $error("fired on a crossed or locked market");

    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |=> !order_fire // if order_fire, then must be !order_fire next cycle
    )
    else $error("order_fire held for >1 cycle");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> $past(cfg_armed) // if order_fire, then must be armed last cycle
    )   
    else $error("order_fire occurred while disarmed");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> $past(symbol_trading) // if order_fire, then must have been allowed to trade last cycle
    )
    else $error("fired into a halted symbol (or one with no H yet)");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> $past(book_ok)
    )
    else $error("fired on a book that lost an order");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> $past(market_valid) // if order_fire, then must be valid last cycle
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
        (fire_count != $past(fire_count)) |-> order_fire
    )
    else $error("fire_count incremented without a fire");
    // every fire had all its conditions true on the update that triggered it
    assert property(
        @(posedge clk) disable iff (!rst_n)
        order_fire |-> $past(price_ok && size_ok && spread_ok)
    )
    else $error("fired with a price, size or spread condition false");
`endif

endmodule
