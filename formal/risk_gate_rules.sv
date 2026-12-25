// what risk_gate always has to do, for any input. prove.py pastes this into a copy of risk_gate, right before its endmodule
// q_* is a 2nd version of what's been sent that only looks at the ports, p_* is what a signal was last cycle
//
// R1 every order is either sent or blocked, in the same cycle it came in
// R2 what goes out is exactly what came in
// R3 nothing goes out disarmed, halted, on a bad book, or without both a bid and a higher ask
// R4 1 share up to the max size
// R5 a buy is at most the band over the ask, a sell is at most the band under the bid
// R6 even if every order on that side fills and none on the other side do, the position stays under the limit
// R7 at least the min gap since the last order
// R8 never more than the max in 1 window
// R9 nothing goes out while new settings load (2 cycles)
// R10 if nothing says no, it goes out
// R11 the counts and the reasons are right
// R12 only a new position forgets what was sent, and new settings never reset the gap or the window
// R13 reset clears everything

logic p_valid = 1'b0; // 0 only in the very first cycle
logic p_rst, p_load, p_new_position, p_out, p_blocked;
logic[223:0] p_limits, f_limits;
logic[31:0] p_bid, p_ask, p_band, p_max_position;
logic signed[31:0] p_position;
// from the 1 copy, so the solver can't imagine 2 that disagree
assign p_position = p_limits[223:192];
assign p_max_position = p_limits[191:160];
assign p_band = p_limits[127:96];
logic[7:0] p_failed;
assign f_limits = {cfg_position, cfg_max_position, cfg_max_shares, cfg_price_band, cfg_min_gap, cfg_max_orders, cfg_window};

always_ff @(posedge clk) begin
    p_valid <= 1'b1;
    p_rst <= !rst_n;
    p_load <= cfg_load;
    p_new_position <= cfg_new_position;
    p_out <= out_fire;
    p_blocked <= blocked;
    p_bid <= best_bid_price;
    p_ask <= best_ask_price;
    p_failed <= f_no;
    p_limits <= f_limits;
end

// it gets reset before it's used
always_comb if (!p_valid) assume(!rst_n);
// what top_csr promises (its R21, R13 and R25): the limits are 0 after a reset and only change with cfg_load
always_comb if (p_valid) begin
    if (p_rst) assume(f_limits == '0 && !cfg_load);
    else if (!cfg_load) assume(f_limits == p_limits);
end

// everything sent since the position was last set, and since each window started
logic[39:0] q_buys, q_sells;
logic[33:0] q_since; // stops at 2^33, past any min gap
logic[31:0] q_age;
logic[32:0] q_in_window;
always_ff @(posedge clk) begin
    if (!rst_n) begin
        q_buys <= '0;
        q_sells <= '0;
        q_since <= 34'h200000000;
        q_age <= '0;
        q_in_window <= '0;
    end
    else begin
        q_buys <= ((cfg_load && cfg_new_position) ? 40'd0 : q_buys) + ((out_fire && out_side) ? {8'd0, out_shares} : 40'd0);
        q_sells <= ((cfg_load && cfg_new_position) ? 40'd0 : q_sells) + ((out_fire && !out_side) ? {8'd0, out_shares} : 40'd0);
        q_since <= out_fire ? 34'd1 : (q_since == 34'h200000000) ? q_since : q_since + 34'd1;
        if (cfg_window != 32'd0 && {1'b0, q_age} + 33'd1 >= {1'b0, cfg_window}) begin
            q_age <= '0;
            q_in_window <= '0;
        end
        else begin
            q_age <= q_age + 32'd1;
            q_in_window <= q_in_window + {32'd0, out_fire};
        end
    end
end

// 40b signed, so nothing in here can wrap
logic signed[39:0] f_shares, f_position, f_max, f_worst, f_room;
logic signed[39:0] f_price, f_limit_price;
assign f_shares = $signed({8'd0, in_shares});
assign f_position = {{8{cfg_position[31]}}, cfg_position};
assign f_max = $signed({8'd0, cfg_max_position});
assign f_worst = in_side ? f_position + $signed(q_buys) + f_shares : $signed(q_sells) + f_shares - f_position;
assign f_room = in_side ? f_max - f_position - $signed(q_buys) : f_max + f_position - $signed(q_sells);
assign f_price = $signed({8'd0, in_price});
assign f_limit_price = in_side ? $signed({8'd0, p_ask}) + $signed({8'd0, p_band}) : $signed({8'd0, p_bid}) - $signed({8'd0, p_band});

logic[7:0] f_no;
always_comb begin
    f_no[0] = !cfg_armed;
    f_no[1] = !symbol_trading || !book_ok || p_bid == 32'd0 || p_ask == 32'hFFFFFFFF || p_bid >= p_ask;
    f_no[2] = f_shares == 0 || f_shares > $signed({8'd0, cfg_max_shares});
    f_no[3] = in_side ? f_price > f_limit_price : f_price < f_limit_price;
    f_no[4] = f_worst > f_max;
    f_no[5] = q_since < {2'd0, cfg_min_gap};
    f_no[6] = q_in_window >= {1'b0, cfg_max_orders};
    f_no[7] = cfg_load || p_load;
end

always_comb if (p_valid) begin
    // R1
    assert(out_fire == (in_fire && !blocked));
    assert(!(blocked && !in_fire));
    // R2
    assert(out_side == in_side && out_price == in_price && out_shares == in_shares);
    // R3 to R10. the cycle after a reset has no market yet, so nothing goes out
    if (!p_rst) assert(out_fire == (in_fire && f_no == 8'd0));
    else assert(!out_fire);
    if (p_rst) begin
        // R13
        assert(sent_count == 32'd0 && blocked_count == 32'd0 && block_reason == 8'd0 && sent_buys == 33'd0 && sent_sells == 33'd0);
    end
end
logic[31:0] p_sent_count, p_blocked_count;
logic p_quiet, p_after_reset;
always_ff @(posedge clk) begin
    p_sent_count <= sent_count;
    p_blocked_count <= blocked_count;
    p_quiet <= !cfg_load && !loading;
    p_after_reset <= p_rst || !p_valid;
end
always_comb if (p_valid && !p_rst) begin
    assert(sent_count == p_sent_count + {31'd0, p_out});
    assert(blocked_count == p_blocked_count + {31'd0, p_blocked});
    // the position isn't worked out yet during a load, so that reason can be wrong then
    if (p_blocked && p_quiet && !p_after_reset) assert(block_reason == p_failed);
end

// the same rules 1 at a time, straight from their sentences, in case f_no itself has a mistake in it
always_comb if (p_valid && out_fire) begin
    assert(cfg_armed && symbol_trading && book_ok && p_bid != 32'd0 && p_ask != 32'hFFFFFFFF && p_bid < p_ask); // R3
    assert(out_shares >= 32'd1 && out_shares <= cfg_max_shares); // R4
    if (out_side) assert({1'b0, out_price} <= {1'b0, p_ask} + {1'b0, p_band}); // R5
    else assert({1'b0, out_price} + {1'b0, p_band} >= {1'b0, p_bid});
    if (out_side) assert(f_position + $signed(q_buys) + $signed({8'd0, out_shares}) <= f_max); // R6
    else assert($signed(q_sells) + $signed({8'd0, out_shares}) - f_position <= f_max);
    assert(q_since >= {2'd0, cfg_min_gap}); // R7
    assert(q_in_window < {1'b0, cfg_max_orders}); // R8
    assert(!cfg_load && !p_load); // R9
end

// HELPERS. they tie the 2nd version to the registers inside, so induction doesn't start from a state that can't happen
// prove.py proves these first, then uses them to prove the rules above
always_comb if (p_valid) begin
    assert({7'd0, sent_buys} == q_buys && {7'd0, sent_sells} == q_sells); // R11, R12
    assert(loading == (p_load && !p_rst));
    if (loading) assert(35'(base_buy) == 35'($signed({3'b0, p_max_position}) - 35'(p_position)) && 35'(base_sell) == 35'($signed({3'b0, p_max_position}) + 35'(p_position)));
    if (!loading && !cfg_load) begin
        assert({{5{room_buy[34]}}, room_buy} == f_max - f_position - $signed(q_buys));
        assert({{5{room_sell[34]}}, room_sell} == f_max + f_position - $signed(q_sells));
    end
    assert((f_worst > f_max) == (f_shares > f_room)); // plain algebra, but slow for a solver to find by itself
    assert(q_buys <= 40'h17FFFFFFF && q_sells <= 40'h17FFFFFFF); // the most room there can ever be: 2^32 - 1 + 2^31
    assert(since_last == ((q_since > 34'h0FFFFFFFF) ? 32'hFFFFFFFF : q_since[31:0]) && q_since <= 34'h200000000);
    assert(window_age == q_age && {1'b0, window_orders} == q_in_window);
    if (!p_rst) begin
        assert(buy_highest == {1'b0, p_ask} + {1'b0, p_band});
        assert(sell_lowest == ((p_bid > p_band) ? p_bid - p_band : 32'd0));
        assert(market_ok == (p_bid != 32'd0 && p_ask != 32'hFFFFFFFF && p_bid < p_ask));
    end
    else assert(!market_ok);
end

`ifdef COVER
// each of these gets asserted as impossible, so the counterexample shows it can happen
logic[7:0] f_cov;
assign f_cov = {8{p_valid && !p_rst}} & {
    out_fire && !out_side && cfg_position < 0, // 7
    in_fire && in_side && f_no == 8'h10 && f_worst - $signed(q_sells) <= f_max, // 6
    out_fire && f_worst == f_max, // 5
    in_fire && f_no == 8'h40 && cfg_max_orders != 32'd0, // 4
    in_fire && f_no == 8'h20, // 3
    in_fire && f_no == 8'h10, // 2
    out_fire && !out_side, // 1
    out_fire && out_side // 0
};
always_comb assert(!f_cov[`COVER]);
`endif
