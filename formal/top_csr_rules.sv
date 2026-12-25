// what top_csr always has to do, for any input. prove.py pastes this into a copy of top_csr, right before its endmodule
// f_*, q_* and n_* are a 2nd version of the registers that only looks at the ports (q = before the last clock edge, n = after)
// p_* is what a signal was last cycle
//
// R1 a response holds until it's taken
// R2 it never waits for READY
// R3 address and data come in either order, and the Nth pairs with the Nth
// R4 a write happens once, and never before both halves are in
// R5 1 response per request, in order
// R6 reads and writes don't block each other
// R7 a read after a write's response sees that write
// R8 only the bytes wstrb marks get written
// R9 every response is OKAY
// R10 each status address reads its own input, as of the last snapshot
// R11 writes to read-only or unmapped addresses do nothing, unmapped reads give 0
// R12 a setting write only changes the staged copy
// R13 a commit puts every setting in use on 1 edge
// R14 a commit disarms
// R15 nothing but a commit (or reset) changes what's in use
// R16 no bits get lost on the way
// R17 only a control write arms, and only with nothing tripped
// R18 a gap, fire, framing error, packet from another session or blocked order disarms and sets its own bit
// R19 it beats an arm in the same cycle
// R20 only software (or reset) clears those bits
// R21 reset clears everything
// R22 even a half finished write or read
// R23 a restart write disarms and pulses restart for 1 cycle, and nothing else pulses it
// R24 a snapshot copies every status input on 1 edge, and nothing else (but reset) changes the copy
// R25 cfg_load pulses in the first cycle new settings are in use, and cfg_new_position only if the position was written since the last commit

logic p_valid = 1'b0; // 0 only in the very first cycle
logic p_rst, p_awfire, p_wfire, p_arfire, p_bvalid, p_bready, p_rvalid, p_rready, p_gap, p_fire, p_frame, p_session, p_blocked;
logic[5:0] p_awreg;
logic[31:0] p_wdata, p_rdata, p_want;
logic[3:0] p_wstrb;
logic[703:0] p_status; // 22 status registers * 32b

always_ff @(posedge clk) begin
    p_valid <= 1'b1;
    p_rst <= !rst_n;
    p_awfire <= s_axi_awvalid && s_axi_awready;
    p_awreg <= s_axi_awaddr[7:2];
    p_wfire <= s_axi_wvalid && s_axi_wready;
    p_wdata <= s_axi_wdata;
    p_wstrb <= s_axi_wstrb;
    p_arfire <= s_axi_arvalid && s_axi_arready;
    p_bvalid <= s_axi_bvalid;
    p_bready <= s_axi_bready;
    p_rvalid <= s_axi_rvalid;
    p_rready <= s_axi_rready;
    p_rdata <= s_axi_rdata;
    p_gap <= gap_detected;
    p_fire <= order_fire;
    p_frame <= frame_error;
    p_session <= session_error;
    p_blocked <= order_blocked;
    p_status <= f_status;
    p_want <= f_want;
end

// the status inputs in address order, written out again from the map
logic[703:0] f_status;
assign f_status = {
    sent_sells[31:0], sent_buys[31:0], 24'd0, block_reason, blocked_count,
    msg_error_count, dup_count,
    19'd0, book_from_open, book_clearing, book_ok, symbol_trading, nasdaq_op_halted, trading_state,
    packet_latency_cycles, fire_latency_max, fire_latency_min, fire_latency_cycles,
    level_collision_count, overflow_count, miss_count, gap_count, packet_count, fire_count,
    spread, best_ask_shares, best_ask_price, best_bid_shares, best_bid_price
};

// the only assumption: it gets reset before it's used
always_comb if (!p_valid) assume(!rst_n);

// model state before the last edge (q) and after it (n)
logic q_afull, q_wfull, n_afull, n_wfull;
logic[5:0] q_reg, n_reg;
logic[31:0] q_data, n_data;
logic[3:0] q_strb, n_strb;
logic[368:0] q_staged, q_used, n_staged, n_used; // {window, max_orders, min_gap, price_band, max_shares, max_position, position, side, locate, size, spread, shares, price}
logic q_wrote_position, n_wrote_position;
logic q_armed, n_armed;
logic[4:0] q_trips, n_trips; // {risk, session, framing, fire, gap}
logic[703:0] q_held, n_held; // status at the last snapshot
logic[31:0] f_mask, f_bits;
logic f_done, f_ctrl, f_commit, f_arm_try, f_restart, f_snapshot;

always_comb begin
    f_done = s_axi_bvalid && (!p_bvalid || p_bready); // a new response, so a write just took effect
    f_mask = {{8{q_strb[3]}}, {8{q_strb[2]}}, {8{q_strb[1]}}, {8{q_strb[0]}}};
    f_bits = q_data & f_mask;
    f_ctrl = f_done && q_reg == 6'd0 && q_strb[0];
    f_commit = f_done && q_reg == 6'd7 && f_bits[0];
    f_arm_try = f_ctrl && q_data[0];
    f_restart = f_done && q_reg == 6'd26 && f_bits[0];
    f_snapshot = f_done && q_reg == 6'd27 && f_bits[0];
    n_held = f_snapshot ? p_status : q_held;

    n_staged = q_staged;
    n_used = q_used;
    n_armed = q_armed;
    n_trips = q_trips;
    n_wrote_position = (q_wrote_position && !f_commit) || (f_done && q_reg == 6'd28 && q_strb != 4'd0);
    if (f_done) begin
        case (q_reg)
            6'd1: n_staged[31:0] = (q_staged[31:0] & ~f_mask) | f_bits;
            6'd2: n_staged[63:32] = (q_staged[63:32] & ~f_mask) | f_bits;
            6'd3: n_staged[95:64] = (q_staged[95:64] & ~f_mask) | f_bits;
            6'd4: n_staged[127:96] = (q_staged[127:96] & ~f_mask) | f_bits;
            6'd5: n_staged[143:128] = (q_staged[143:128] & ~f_mask[15:0]) | f_bits[15:0];
            6'd6: n_staged[144] = q_strb[0] ? q_data[0] : q_staged[144];
            default: ;
        endcase
        for (int i = 0; i < 7; i++) begin
            if (q_reg == 6'(28 + i)) n_staged[145 + 32*i +: 32] = (q_staged[145 + 32*i +: 32] & ~f_mask) | f_bits;
        end
    end
    if (f_commit) begin
        n_used = q_staged;
        n_armed = 1'b0;
    end
    if (f_ctrl) begin
        n_armed = q_data[0] && q_trips == 5'd0;
        n_trips = q_trips & ~q_data[6:2];
    end
    if (f_restart) n_armed = 1'b0;
    n_trips = n_trips | {p_blocked, p_session, p_frame, p_fire, p_gap};
    if (p_blocked || p_session || p_frame || p_fire || p_gap) n_armed = 1'b0;

    n_afull = (q_afull && !f_done) || p_awfire;
    n_wfull = (q_wfull && !f_done) || p_wfire;
    n_reg = p_awfire ? p_awreg : q_reg;
    n_data = p_wfire ? p_wdata : q_data;
    n_strb = p_wfire ? p_wstrb : q_strb;

    if (p_rst) begin
        {n_afull, n_wfull, n_armed, n_trips} = '0;
        n_staged = '0;
        n_used = '0;
        n_held = '0;
        n_wrote_position = 1'b0;
    end
end

always_ff @(posedge clk) begin
    {q_afull, q_wfull, q_reg, q_data, q_strb} <= {n_afull, n_wfull, n_reg, n_data, n_strb};
    {q_staged, q_used, q_armed, q_trips} <= {n_staged, n_used, n_armed, n_trips};
    q_held <= n_held;
    q_wrote_position <= n_wrote_position;
end

// what a read accepted this cycle has to come back with
logic[31:0] f_want;
always_comb begin
    case (s_axi_araddr[7:2])
        6'd0: f_want = {25'd0, n_trips, n_used[144], n_armed};
        6'd1: f_want = n_used[31:0];
        6'd2: f_want = n_used[63:32];
        6'd3: f_want = n_used[95:64];
        6'd4: f_want = n_used[127:96];
        6'd5: f_want = {16'd0, n_used[143:128]};
        6'd6: f_want = {31'd0, n_used[144]};
        default: f_want = 32'd0;
    endcase
    for (int i = 0; i < 18; i++) begin
        if (s_axi_araddr[7:2] == 6'(8 + i)) f_want = n_held[32*i +: 32];
    end
    for (int i = 0; i < 4; i++) begin
        if (s_axi_araddr[7:2] == 6'(35 + i)) f_want = n_held[576 + 32*i +: 32];
    end
    for (int i = 0; i < 7; i++) begin
        if (s_axi_araddr[7:2] == 6'(28 + i)) f_want = n_used[145 + 32*i +: 32];
    end
end

always_comb if (p_valid) begin
    if (p_rst) begin
        // R21, R22: reset clears everything, half done transactions included
        assert(!s_axi_bvalid && !s_axi_rvalid && s_axi_awready && s_axi_wready && s_axi_arready);
        assert(!cfg_armed && !restart && {cfg_window, cfg_max_orders, cfg_min_gap, cfg_price_band, cfg_max_shares, cfg_max_position, cfg_position, cfg_side, cfg_stock_locate, cfg_size_min, cfg_spread_max, cfg_order_shares, cfg_trigger_price} == '0);
    end
    else begin
        // R1: held until taken
        if (p_bvalid && !p_bready) assert(s_axi_bvalid);
        if (p_rvalid && !p_rready) assert(s_axi_rvalid && s_axi_rdata == p_rdata);
        // R2, R4: a whole write takes effect on the next edge, unless the last response is still waiting. no READY in here
        if (q_afull && q_wfull && !p_bvalid) assert(s_axi_bvalid);
        // R3, R4, R5: a response only with a whole write behind it, and never a 2nd address or data on top of one
        if (f_done) assert(q_afull && q_wfull);
        if (p_awfire) assert(!q_afull);
        if (p_wfire) assert(!q_wfull);
        // R5, R7, R10, R11: every read answers on the next cycle, with the right thing, and nothing else does
        if (p_arfire) assert(s_axi_rvalid && s_axi_rdata == p_want);
        if (s_axi_rvalid && !p_arfire) assert(p_rvalid && !p_rready);
    end
    // R2, R6: only its own unfinished business keeps a channel closed
    assert(s_axi_awready || n_afull);
    assert(s_axi_wready || n_wfull);
    assert(s_axi_arready || s_axi_rvalid);
    // R9
    assert(s_axi_bresp == 2'd0 && s_axi_rresp == 2'd0);
    // R8, R12, R13, R15, R16: settings are exactly the model's
    assert({cfg_window, cfg_max_orders, cfg_min_gap, cfg_price_band, cfg_max_shares, cfg_max_position, cfg_position, cfg_side, cfg_stock_locate, cfg_size_min, cfg_spread_max, cfg_order_shares, cfg_trigger_price} == n_used);
    // R14
    if (n_used != q_used && !p_rst) assert(f_commit && !cfg_armed);
    // R17 to R20
    assert(cfg_armed == n_armed);
    if (cfg_armed) assert(n_trips == 5'd0);
    if (cfg_armed && !q_armed) assert(f_arm_try && q_trips == 5'd0);
    if ((p_gap || p_fire || p_frame || p_session || p_blocked) && !p_rst) assert(!cfg_armed);
    // R23. R24 is in f_want, since a read is the only way to see the copy
    assert(restart == (f_restart && !p_rst));
    if (restart) assert(!cfg_armed);
    // R25
    assert(cfg_load == (f_commit && !p_rst));
    assert(cfg_new_position == (f_commit && q_wrote_position && !p_rst));
    if (n_used != q_used && !p_rst) assert(cfg_load);
end

// not rules. they tie the model to the registers inside, so induction doesn't start from a state that can't happen
always_comb if (p_valid) begin
    assert({status_held[6'h26:6'h23], status_held[6'h19:6'h08]} == n_held && status_held[6'h22:6'h1A] == '0);
    assert(position_written == n_wrote_position);
    assert({risk_tripped, session_tripped, frame_tripped, fire_tripped, gap_tripped} == n_trips);
    assert({shadow_window, shadow_max_orders, shadow_min_gap, shadow_price_band, shadow_max_shares, shadow_max_position, shadow_position, shadow_side, shadow_stock_locate, shadow_size_min, shadow_spread_max, shadow_order_shares, shadow_trigger_price} == n_staged);
    assert(aw_held == n_afull && w_held == n_wfull);
    if (n_afull) assert(aw_index == n_reg);
    if (n_wfull) assert(w_data == n_data && w_strb == n_strb);
end

`ifdef COVER
// each of these gets asserted as impossible, so the counterexample shows it can happen
logic[16:0] f_cov;
assign f_cov = {17{p_valid && !p_rst}} & {
    f_commit && q_wrote_position && n_used[176:145] != q_used[176:145], // 16 R25 a new position
    p_blocked && q_armed, // 15 R18 blocked order while armed
    p_arfire && q_held != n_held && p_want != 32'd0, // 14 R24 a read on the same edge as a snapshot
    f_restart && q_armed, // 13 R23 restart while armed
    p_session && q_armed, // 12 R18 another session while armed
    p_awfire && q_wfull, // 11 R3 data first
    f_ctrl && (q_strb != 4'hF), // 10 R8 partial write
    f_arm_try && q_trips != 5'd0 && !cfg_armed, // 9 R20 arm refused
    f_ctrl && (q_trips & q_data[6:2]) != 5'd0 && n_trips == 5'd0, // 8 R20 clear
    f_arm_try && q_trips == 5'd0 && p_gap, // 7 R19 gap beats an arm
    q_armed && p_fire && p_gap && p_frame, // 6 R18 all 3 at once
    f_commit && q_armed && n_used != q_used, // 5 R14 commit while armed
    p_bvalid && !p_bready && q_afull && q_wfull, // 4 a 2nd write waiting on a stuck response
    p_bvalid && !p_bready && p_arfire, // 3 R6 read past a stuck write response
    p_rvalid && !p_rready && f_done, // 2 R6 write past a stuck read
    p_arfire && p_want != 32'd0 && f_done, // 1 read and write landing together
    cfg_armed && n_used[144] && n_used[143:128] != 16'd0 // 0 armed with real settings
};
always_comb assert(!f_cov[`COVER]);
`endif
