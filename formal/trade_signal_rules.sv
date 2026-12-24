// what trade_signal always has to do, for any input. prove.py pastes this into a copy of trade_signal, right before its endmodule
// p_* is what a signal was last cycle, so every check looks at what the last clock edge did
//
// R1 it only fires on a book update while armed
// R2 never if the stock is halted, the book isn't ok, a side is empty, or the bid is at or above the ask
// R3 a buy needs the ask at or under the trigger, a sell needs the bid at or over it
// R4 enough shares at that price
// R5 the spread isn't over the max
// R6 if nothing says no it always fires, 1 cycle later (except right after a fire)
// R7 the order is the side, trigger price and size that were in use on that edge
// R8 a fire is 1 cycle long and never back to back
// R9 the count goes up by 1 on a fire and never otherwise
// R10 the stamps are from the msg that fired
// R11 reset clears everything and nothing fires during it
// R12 never an order for 0 shares

logic p_valid = 1'b0; // 0 only in the very first cycle
logic p_rst, p_update, p_armed, p_trading, p_book_ok, p_side, p_fired;
logic[31:0] p_bid, p_bid_shares, p_ask, p_ask_shares, p_trigger, p_shares, p_spread_max, p_size_min, p_ingress, p_packet, p_count;

always_ff @(posedge clk) begin
    p_valid <= 1'b1;
    p_rst <= !rst_n;
    p_update <= book_valid;
    p_armed <= cfg_armed;
    p_trading <= symbol_trading;
    p_book_ok <= book_ok;
    p_side <= cfg_side;
    p_fired <= order_fire;
    p_bid <= best_bid_price;
    p_bid_shares <= best_bid_shares;
    p_ask <= best_ask_price;
    p_ask_shares <= best_ask_shares;
    p_trigger <= cfg_trigger_price;
    p_shares <= cfg_order_shares;
    p_spread_max <= cfg_spread_max;
    p_size_min <= cfg_size_min;
    p_ingress <= msg_ingress_cycle;
    p_packet <= msg_packet_cycle;
    p_count <= fire_count;
end

// the only assumption: it gets reset before it's used
always_comb if (!p_valid) assume(!rst_n);

// 33b so the subtraction can't wrap
logic signed[32:0] f_spread;
logic f_market, f_good;
assign f_spread = $signed({1'b0, p_ask}) - $signed({1'b0, p_bid});
assign f_market = p_bid != 32'd0 && p_ask != 32'hFFFFFFFF && f_spread > 0;
assign f_good = p_update && p_armed && p_trading && p_book_ok && f_market
    && (p_side ? !(p_ask > p_trigger) : !(p_bid < p_trigger))
    && !((p_side ? p_ask_shares : p_bid_shares) < p_size_min)
    && !(f_spread > $signed({1'b0, p_spread_max}))
    && p_shares != 32'd0;

always_comb if (p_valid) begin
    if (p_rst) begin
        // R11
        assert(!order_fire && fire_count == 32'd0 && order_price == 32'd0 && order_shares == 32'd0 && !order_side);
    end
    else begin
        // R1 to R6, R8, R12: exactly when nothing says no, and not right after a fire
        assert(order_fire == (f_good && !p_fired));
        // R7, R10
        if (order_fire) begin
            assert(order_side == p_side && order_price == p_trigger && order_shares == p_shares);
            assert(order_ingress_cycle == p_ingress && order_packet_cycle == p_packet);
        end
        // R9
        assert(fire_count == p_count + {31'd0, order_fire});
    end
end

// the same rules 1 at a time, straight from their sentences, in case f_good itself has a mistake in it
always_comb if (p_valid && order_fire) begin
    assert(p_update && p_armed); // R1
    assert(p_trading && p_book_ok && p_bid < p_ask && p_bid != 32'd0 && p_ask != 32'hFFFFFFFF); // R2
    if (p_side) assert(p_ask <= p_trigger && p_ask_shares >= p_size_min); // R3, R4
    else assert(p_bid >= p_trigger && p_bid_shares >= p_size_min);
    assert(p_ask - p_bid <= p_spread_max); // R5
    assert(!p_fired && !p_rst); // R8, R11
    assert(order_shares != 32'd0); // R12
end

`ifdef COVER
// each of these gets asserted as impossible, so the counterexample shows it can happen
logic[6:0] f_cov;
assign f_cov = {7{p_valid && !p_rst}} & {
    fire_count == 32'd2 && order_fire, // 6
    p_fired && f_good, // 5
    p_update && p_armed && !f_good && p_shares == 32'd0 && p_trading && p_book_ok && f_market, // 4
    order_fire && p_ask - p_bid == p_spread_max, // 3
    order_fire && p_side && p_ask < p_trigger, // 2
    order_fire && !p_side, // 1
    order_fire && p_side // 0
};
always_comb assert(!f_cov[`COVER]);
`endif
