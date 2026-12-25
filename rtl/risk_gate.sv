/* verilator lint_off UNUSEDSIGNAL */

// the last check before an order leaves. trade_signal asks if it's a good trade, this asks if it's safe to send
// it adds no cycles: the slow math is done before the order shows up, so all that's left is compares,
// and those happen on the way into the next module's registers
// every limit is 0 after a reset, so nothing gets out until software sets them
module risk_gate(
    input logic clk,
    input logic rst_n,

    // the order from trade_signal (or whatever algorithm is in its place)
    input logic in_fire, // pulse
    input logic in_side, // buy=1 or sell=0
    input logic[31:0] in_price,
    input logic[31:0] in_shares,

    // market
    input logic[31:0] best_bid_price,
    input logic[31:0] best_ask_price,
    input logic symbol_trading,
    input logic book_ok,

    // limits in use, from top_csr
    input logic cfg_armed,
    input logic signed[31:0] cfg_position, // shares we really have, negative = short
    input logic[31:0] cfg_max_position, // most shares either way, long or short
    input logic[31:0] cfg_max_shares, // biggest single order
    input logic[31:0] cfg_price_band, // how far past the market our price can be
    input logic[31:0] cfg_min_gap, // cycles between orders
    input logic[31:0] cfg_max_orders, // per window
    input logic[31:0] cfg_window, // cycles, 0 = the window never ends
    input logic cfg_load, // pulse in the first cycle new settings are in use
    input logic cfg_new_position, // with cfg_load: software just told us the real position, so everything sent before is settled

    // the order going out, same cycle it came in
    output logic out_fire, // pulse
    output logic out_side,
    output logic[31:0] out_price,
    output logic[31:0] out_shares,

    // status
    output logic blocked, // pulse, trips the kill switch
    output logic[31:0] sent_count,
    output logic[31:0] blocked_count,
    output logic[7:0] block_reason, // every check the last blocked order failed
    output logic[32:0] sent_buys, // shares sent since software last set the position
    output logic[32:0] sent_sells
);

    /*
    price: the furthest a buy or a sell can be from the market
    worked out on the same edge trade_signal decides on, so both saw the same market
    */
    logic[32:0] buy_highest; // 33b so ask + band can't wrap
    logic[31:0] sell_lowest;
    logic market_ok;

    always_ff @(posedge clk) begin
        if (!rst_n) begin
            buy_highest <= '0;
            sell_lowest <= 32'hFFFFFFFF;
            market_ok <= '0;
        end
        else begin
            buy_highest <= {1'b0, best_ask_price} + {1'b0, cfg_price_band};
            sell_lowest <= (best_bid_price > cfg_price_band) ? (best_bid_price - cfg_price_band) : '0;
            market_ok <= (best_bid_price != '0) && (best_ask_price != 32'hFFFFFFFF) && (best_bid_price < best_ask_price);
        end
    end

    /*
    position: how many more shares we could buy or sell and still be under the limit if every order fills
    a buy we sent can't make room for more sells (or the other way around), since it might never fill
    35b signed: max (32b) - position (32b signed) - sent (33b)
    */
    logic signed[34:0] room_buy;
    logic signed[34:0] room_sell;
    logic signed[34:0] base_buy;
    logic signed[34:0] base_sell;
    logic loading; // room is a cycle behind base

    always_ff @(posedge clk) begin
        if (!rst_n) begin
            room_buy <= '0;
            room_sell <= '0;
            base_buy <= '0;
            base_sell <= '0;
            loading <= '0;
            sent_buys <= '0;
            sent_sells <= '0;
        end
        else begin
            loading <= cfg_load;
            if (cfg_load) begin
                base_buy <= $signed({3'b0, cfg_max_position}) - 35'(cfg_position);
                base_sell <= $signed({3'b0, cfg_max_position}) + 35'(cfg_position);
                if (cfg_new_position) begin
                    sent_buys <= '0;
                    sent_sells <= '0;
                end
            end
            if (loading) begin
                room_buy <= base_buy - $signed({2'b0, sent_buys});
                room_sell <= base_sell - $signed({2'b0, sent_sells});
            end
            if (out_fire) begin // never during a load, those get blocked
                if (in_side) begin
                    sent_buys <= sent_buys + {1'b0, in_shares};
                    room_buy <= room_buy - $signed({3'b0, in_shares});
                end
                else begin
                    sent_sells <= sent_sells + {1'b0, in_shares};
                    room_sell <= room_sell - $signed({3'b0, in_shares});
                end
            end
        end
    end

    /*
    rate: a min gap between orders, and a max per window
    new settings don't reset these, or software stuck in a loop could get around them
    */
    logic[31:0] since_last; // cycles since the last order, stops at the top
    logic[31:0] window_age;
    logic[31:0] window_orders;

    always_ff @(posedge clk) begin
        if (!rst_n) begin
            since_last <= 32'hFFFFFFFF;
            window_age <= '0;
            window_orders <= '0;
        end
        else begin
            if (out_fire) begin
                since_last <= 32'd1;
            end
            else if (since_last != 32'hFFFFFFFF) begin
                since_last <= since_last + 32'd1;
            end

            if (cfg_window != '0 && window_age >= cfg_window - 32'd1) begin
                window_age <= '0;
                window_orders <= '0;
            end
            else begin
                window_age <= window_age + 32'd1;
                if (out_fire) begin // only an enable, adding out_fire itself would put a 32b add after all the checks
                    window_orders <= window_orders + 32'd1;
                end
            end
        end
    end

    /*
    the checks, all side by side
    */
    logic[7:0] failed;
    always_comb begin
        failed[0] = !cfg_armed; // an algorithm someone swaps in might not look at these first 2
        failed[1] = !symbol_trading || !book_ok || !market_ok;
        failed[2] = (in_shares == '0) || (in_shares > cfg_max_shares);
        failed[3] = in_side ? ({1'b0, in_price} > buy_highest) : (in_price < sell_lowest);
        failed[4] = $signed({3'b0, in_shares}) > (in_side ? room_buy : room_sell);
        failed[5] = since_last < cfg_min_gap;
        failed[6] = window_orders >= cfg_max_orders;
        failed[7] = cfg_load || loading;
    end

    assign out_fire = in_fire && (failed == '0);
    assign out_side = in_side;
    assign out_price = in_price;
    assign out_shares = in_shares;
    assign blocked = in_fire && (failed != '0);

    always_ff @(posedge clk) begin
        if (!rst_n) begin
            sent_count <= '0;
            blocked_count <= '0;
            block_reason <= '0;
        end
        else begin
            if (out_fire) begin
                sent_count <= sent_count + 32'd1;
            end
            if (blocked) begin
                blocked_count <= blocked_count + 32'd1;
                block_reason <= failed;
            end
        end
    end

`ifdef SIM
    assert property(
        @(posedge clk) disable iff (!rst_n)
        in_fire |-> (out_fire != blocked)
    ) else $error("an order has to be sent or blocked, never both or neither");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        out_fire |-> (cfg_armed && symbol_trading && book_ok && in_shares != '0 && in_shares <= cfg_max_shares)
    ) else $error("let out an order it shouldn't have");
    // the whole point: even if every buy fills and no sell does, we're not over
    assert property(
        @(posedge clk) disable iff (!rst_n)
        (out_fire && in_side) |-> (36'(cfg_position) + $signed({3'b0, sent_buys}) + $signed({4'b0, in_shares}) <= $signed({4'b0, cfg_max_position}))
    ) else $error("this buy could put us over the position limit");
    assert property(
        @(posedge clk) disable iff (!rst_n)
        (out_fire && !in_side) |-> ($signed({3'b0, sent_sells}) + $signed({4'b0, in_shares}) - 36'(cfg_position) <= $signed({4'b0, cfg_max_position}))
    ) else $error("this sell could put us over the position limit");
`endif
endmodule
