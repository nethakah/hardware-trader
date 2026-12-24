/* verilator lint_off UNUSEDSIGNAL */
/* verilator lint_off UNUSEDPARAM */

// the order book for 1 symbol, rebuilt 1 msg at a time
// - L3: every live order, a hash table by order ref (1024 buckets of 4)
// - L2: total shares at each price, a ladder per side indexed by tick
// - L1: best bid and ask, published with book_valid
module order_book
    import msg_pkg::*;
(
    input logic clk,
    input logic rst_n,
    input logic restart, // 1 cycle pulse from software: start over with an empty book

    // slave - parsed msgs incoming from itch_parser.sv
    input msg_t s_axis_tdata,
    input logic s_axis_tvalid,
    output logic s_axis_tready,

    // which symbol this book tracks - written by software over axi4-lite
    input logic[15:0] cfg_stock_locate,

    // top of book (updated when a msg changes it)
    output logic[31:0] best_bid_price,
    output logic[31:0] best_bid_shares,
    output logic[31:0] best_ask_price,
    output logic[31:0] best_ask_shares,
    output logic book_valid,
    output logic[31:0] msg_ingress_cycle, // stamps of the msg behind the current book_valid
    output logic[31:0] msg_packet_cycle,

    // can this symbol trade right now (from H/h)
    // starts blocked until an H 'T', since the spec says a symbol with no H counts as halted
    output logic[7:0] trading_state, // last H state: 'T' trading / 'H' halted / 'P' paused / 'Q' quotation only / 0 = no H yet
    output logic nasdaq_op_halted, // Nasdaq itself halted the symbol (h with market code 'Q')
    output logic symbol_trading, // H said 'T' and Nasdaq itself isn't halted

    // 1 = the book has every order: here since the open and lost none since
    // a lost order never comes back, so this only recovers with a new book
    output logic book_ok,
    // saw S 'S', which comes right before the day's 1st order
    // an H 'T' can't stand in for it, since one also comes whenever a halt lifts
    output logic book_from_open,
    output logic book_clearing, // wiping itself after a reset, restart or symbol switch, takes no msgs until it's done

    // status updates
    output logic[31:0] overflow_count, // no free slot in bucket to Add
    output logic[31:0] miss_count, // msgs for an order we don't have, or for more shares than it has left
    output logic [31:0] level_collision_count // slot taken by another price, or not a whole penny
);
    logic[31:0] top_bid_price;
    logic[31:0] top_bid_shares;
    logic[31:0] top_ask_price;
    logic[31:0] top_ask_shares;

    assign best_bid_price = top_bid_price;
    assign best_bid_shares = top_bid_shares;
    assign best_ask_price = top_ask_price;
    assign best_ask_shares = top_ask_shares;
    
    typedef enum logic[2:0]{
        IDLE = 3'd0,
        READ_BUCKET = 3'd1,
        FIND_ORDER = 3'd2, // search the bucket (an add reads its level here too)
        READ_LEVEL = 3'd3, // everything else only knows its price now
        UPDATE = 3'd4, // write L3 and L2
        RESCAN = 3'd5, // check every slot for the new top
        WALK = 3'd6, // top level emptied, step 1 tick at a time to the next one
        CLEAR = 3'd7 // zero every memory, 1 address a cycle
    } book_state_enum;
    book_state_enum state;
    // ADD (4): IDLE -> READ_BUCKET -> FIND_ORDER -> UPDATE
    // E/D/X (5): IDLE -> READ_BUCKET -> FIND_ORDER -> READ_LEVEL -> UPDATE
    // U (8): the E/D/X path on the old order, then READ_BUCKET -> FIND_ORDER -> UPDATE as an add of the new one
    // if the top level empties: UPDATE -> WALK, then RESCAN only if nothing turns up in 1024 ticks (in a U, this runs between the 2 halves)

    logic[BUCKET_BITS-1:0] book_mem[NUM_BUCKETS]; // L3, 1 read gets the whole bucket
    logic[LEVEL_BITS-1:0] bid_levels[NUM_LEVELS]; // L2 bids
    logic[LEVEL_BITS-1:0] ask_levels[NUM_LEVELS]; // L2 asks

    msg_t curr_msg;
    // curr_msg can't change until after its book_valid is out, so these always match it
    assign msg_ingress_cycle = curr_msg.ingress_cycle;
    assign msg_packet_cycle = curr_msg.packet_cycle;
    logic[BOOK_ADDR_WIDTH-1:0] curr_bucket; // the order's bucket
    bucket_t bucket_data;

    // L2 registers (latched in FIND_ORDER)
    level_t level_data;
    logic[LEVEL_ADDR_WIDTH-1:0] curr_level; // the price's ladder slot
    logic curr_is_buy; // which side's array to use
    logic[31:0] curr_price;
    logic[31:0] shares_removed; // shares leaving this level
    logic order_left; // the whole order is leaving

    assign symbol_trading = (trading_state == "T") && !nasdaq_op_halted;

    // a symbol switch or a restart, either way everything in here is for something else now
    logic[15:0] prev_stock_locate;
    logic start_over;
    assign start_over = (cfg_stock_locate != prev_stock_locate) || restart;

    // HI between a U's 2 halves (old order out, new one not in yet)
    logic rpl_pending;

    // the memories take whole words, so the next one gets built first
    bucket_t bucket_next;
    level_t level_next;

    // the slot really holds this price
    logic level_match;
    assign level_match = level_data.valid && (level_data.price == curr_price);

    // the top level is emptying and there are others, so don't publish until WALK finds the new top
    logic top_leaving;
    assign top_leaving = level_match && (level_data.order_count == 16'd1) && order_left
                         && ((curr_is_buy && curr_price == top_bid_price && bid_level_count != 1)
                             || (!curr_is_buy && curr_price == top_ask_price && ask_level_count != 1));

    // an add needs its slot empty or already at its price
    logic add_has_level;
    assign add_has_level = (level_match || !level_data.valid) && !off_tick(curr_price);

    logic book_lost; // a miss, overflow or collision since the book was last empty
    assign book_ok = book_from_open && !book_lost;

    // looking for the new top (WALK and RESCAN)
    logic[LEVEL_ADDR_WIDTH-1:0] rescan_index;
    logic rescan_is_buy;
    logic[31:0] rescan_best_price;
    logic[31:0] rescan_best_shares;

    // its own wire because you can't cast and pick a field in 1 step
    level_t rescan_level;
    always_comb begin
        if (rescan_is_buy) rescan_level = level_t'(bid_levels[rescan_index]);
        else rescan_level = level_t'(ask_levels[rescan_index]);
    end

    // levels per side, so losing the last one empties the side right away with no search
    logic[LEVEL_ADDR_WIDTH:0] bid_level_count; // 0 to NUM_LEVELS, so 1 extra bit
    logic[LEVEL_ADDR_WIDTH:0] ask_level_count;

    // WALK steps 1 tick at a time from the old top, so the first level it hits is the new top
    // nothing in 1024 ticks means it saw every slot once, so the best one it saw is the top
    // unless it crossed $1: the tick changes there and slots repeat, so RESCAN checks them all
    logic[31:0] walk_price;
    logic[LEVEL_ADDR_WIDTH-1:0] walk_slot; // registered, to keep the slot math out of the read path
    logic[LEVEL_ADDR_WIDTH-1:0] walk_count;
    logic walk_crossed_dollar;
    level_t walk_level;
    always_comb begin
        if (rescan_is_buy) walk_level = level_t'(bid_levels[walk_slot]);
        else walk_level = level_t'(ask_levels[walk_slot]);
    end
    logic walk_found;
    assign walk_found = walk_level.valid && (walk_level.price == walk_price);

    level_t scan_level;
    assign scan_level = (state == WALK) ? walk_level : rescan_level;

    // includes this cycle's slot, since the last slot and the answer land on the same edge
    logic rescan_take;
    logic[31:0] rescan_next_price;
    logic[31:0] rescan_next_shares;
    always_comb begin
        if (rescan_is_buy) begin // higher bid replaces
            rescan_take = scan_level.valid && (scan_level.price > rescan_best_price);
        end
        else begin // lower ask replaces
            rescan_take = scan_level.valid && (scan_level.price < rescan_best_price);
        end
        rescan_next_price = rescan_take ? scan_level.price : rescan_best_price;
        rescan_next_shares = rescan_take ? scan_level.total_shares : rescan_best_shares;
    end

    // check all 4 slots of the bucket at once
    logic[ENTRIES_PER_BUCKET-1:0] match_hit; // is this the order we want
    logic[ENTRIES_PER_BUCKET-1:0] free_hit; // is this slot empty
    always_comb begin
        for (int i = 0; i < ENTRIES_PER_BUCKET; i++) begin
            match_hit[i] = bucket_data[i].valid && (bucket_data[i].order_ref_num == curr_msg.order_ref_num);
            free_hit[i] = !bucket_data[i].valid;
        end
    end
    logic match_found;
    logic free_found;
    logic[$clog2(ENTRIES_PER_BUCKET)-1:0] match_index;
    logic[$clog2(ENTRIES_PER_BUCKET)-1:0] free_index;
    always_comb begin
        match_found = |match_hit;
        free_found = |free_hit;

        match_index = '0;
        free_index = '0;
        for (int i = 0; i < ENTRIES_PER_BUCKET; i++) begin
            if (match_hit[i]) begin
                match_index = $clog2(ENTRIES_PER_BUCKET)'(i); 
            end
            if (free_hit[i]) begin
                free_index = $clog2(ENTRIES_PER_BUCKET)'(i); 
            end
        end
    end

    // 1 msg at a time, and none in the cycle a CLEAR gets started
    assign s_axis_tready = (state == IDLE) && !start_over;

    // a reset doesn't touch the memories, so CLEAR zeroes them (1024 cycles, with upstream held off)
    // it counts in curr_bucket and curr_level so each memory keeps 1 write address (LUTRAM has 1 write port, and that's the longest path)
    assign book_clearing = (state == CLEAR) || start_over;
    if (NUM_BUCKETS != NUM_LEVELS) begin : g_clear_needs_same_depth
        $error("CLEAR walks the buckets and ladders together, so they need the same depth");
    end

    always_comb begin
        bucket_next = bucket_data;
        if (curr_msg.msg_type == MSG_ADD) begin
            bucket_next[free_index].valid = 1'b1;
            bucket_next[free_index].is_buy = curr_msg.is_buy;
            bucket_next[free_index].stock_locate = curr_msg.stock_locate;
            bucket_next[free_index].price = curr_msg.price;
            bucket_next[free_index].shares = curr_msg.shares;
            bucket_next[free_index].order_ref_num = curr_msg.order_ref_num;
        end
        else if (!order_left) begin
            bucket_next[match_index].shares = bucket_data[match_index].shares - shares_removed;
        end
        else begin
            bucket_next[match_index].valid = '0;
        end
    end
    always_comb begin
        level_next = level_data;
        if (curr_msg.msg_type == MSG_ADD) begin
            if (level_match) begin // level exists
                level_next.total_shares = level_data.total_shares + curr_msg.shares;
                level_next.order_count = level_data.order_count + 16'd1;
            end
            else begin // create fresh level
                level_next = '0;
                level_next.valid = 1'b1;
                level_next.price = curr_msg.price;
                level_next.total_shares = curr_msg.shares;
                level_next.order_count = 16'd1;
            end
        end
        else begin
            if (level_data.order_count == 16'd1 && order_left) begin
                // last order at this price
                level_next.valid = '0;
            end
            else begin
                level_next.total_shares = level_data.total_shares - shares_removed;
                if (order_left) begin
                    level_next.order_count = level_data.order_count - 16'd1;
                end
            end
        end
    end


    always_ff @(posedge clk) begin
        if (!rst_n) begin
            state <= CLEAR;
            curr_bucket <= '0;
            curr_level <= '0;
            overflow_count <= '0;
            miss_count <= '0;
            level_collision_count <= '0;
            book_lost <= '0;
            book_from_open <= '0;
            book_valid <= '0;
            rpl_pending <= '0;
            bid_level_count <= '0;
            ask_level_count <= '0;

            trading_state <= '0;
            nasdaq_op_halted <= '0;
            prev_stock_locate <= cfg_stock_locate;

            top_bid_shares <= '0;
            top_ask_shares <= '0;
            top_bid_price <= '0; // new bids win by being higher
            top_ask_price <= 32'hFFFFFFFF; // new asks win by being lower
        end
        else begin
            book_valid <= '0; // 1 cycle pulse

            // blocked until the new symbol's (or new session's) own H
            prev_stock_locate <= cfg_stock_locate;
            if (start_over) begin
                trading_state <= '0;
                nasdaq_op_halted <= '0;
            end

            case (state)
                IDLE: begin
                    // S is for every symbol (its locate is 0), so it's checked before the locate
                    if (s_axis_tvalid && s_axis_tready && (s_axis_tdata.msg_type == MSG_SYS)) begin
                        if (s_axis_tdata.order_ref_num[63:56] == "S") begin
                            book_from_open <= 1'b1;
                        end
                    end
                    else if (s_axis_tvalid && s_axis_tready && (s_axis_tdata.stock_locate==cfg_stock_locate)) begin
                        case (s_axis_tdata.msg_type)
                            // H/h only say if we can trade, the book doesn't change
                            MSG_ACT: begin
                                trading_state <= s_axis_tdata.trading_state;
                            end
                            MSG_OPH: begin
                                // a BX or PSX halt doesn't stop trading on Nasdaq
                                if (s_axis_tdata.market_code == "Q") begin
                                    nasdaq_op_halted <= (s_axis_tdata.op_halt_action != "T"); // anything but 'T' counts as halted
                                end
                            end

                            default: begin
                                curr_msg <= s_axis_tdata;
                                curr_bucket <= hash_order_ref(s_axis_tdata.order_ref_num);
                                state <= READ_BUCKET;
                            end
                        endcase
                    end
                end

                READ_BUCKET: begin
                    bucket_data <= bucket_t'(book_mem[curr_bucket]);
                    state <= FIND_ORDER;
                end

                FIND_ORDER: begin
                    if (curr_msg.msg_type == MSG_ADD) begin
                        // an add brings its price, so its level can be read now
                        curr_price <= curr_msg.price;
                        curr_is_buy <= curr_msg.is_buy;
                        curr_level <= price_slot(curr_msg.price);
                        level_data <= curr_msg.is_buy ?
                                      level_t'(bid_levels[price_slot(curr_msg.price)]) : level_t'(ask_levels[price_slot(curr_msg.price)]);
                        state <= UPDATE;
                    end
                    else if (match_found) begin
                        // everything else gets its price from the order, so the level takes 1 more cycle
                        curr_price <= bucket_data[match_index].price;
                        curr_is_buy <= bucket_data[match_index].is_buy;
                        curr_level <= price_slot(bucket_data[match_index].price);

                        // D and U take the whole order (U's shares belong to the new one), E and X only if nothing's left
                        if (curr_msg.msg_type == MSG_DEL || curr_msg.msg_type == MSG_RPL || curr_msg.shares >= bucket_data[match_index].shares) begin
                            shares_removed <= bucket_data[match_index].shares;
                            order_left <= 1'b1;
                        end
                        else begin
                            // partial fill
                            shares_removed <= curr_msg.shares;
                            order_left <= '0;
                        end

                        // can't trade or cancel shares that aren't there, so our copy of this order was already wrong
                        if ((curr_msg.msg_type == MSG_EXC || curr_msg.msg_type == MSG_CXL) && curr_msg.shares > bucket_data[match_index].shares) begin
                            miss_count <= miss_count + 32'd1;
                            book_lost <= 1'b1;
                        end
                        state <= READ_LEVEL;
                    end
                    else begin
                        // we never saw this order's add
                        miss_count <= miss_count + 32'd1;
                        book_lost <= 1'b1;
                        state <= IDLE;
                    end
                end 

                READ_LEVEL: begin
                    level_data <= curr_is_buy ? level_t'(bid_levels[curr_level]) : level_t'(ask_levels[curr_level]);
                    state <= UPDATE;
                end

                // L3 and L2 both get written in this 1 cycle
                UPDATE: begin
                    // U goes around again to add the new order
                    state <= (curr_msg.msg_type == MSG_RPL) ? READ_BUCKET : IDLE;
                    case (curr_msg.msg_type)

                        MSG_ADD: begin
                            if (free_found) begin
                                // L3
                                book_mem[curr_bucket] <= bucket_next;
                            
                                // L2
                                if (level_match && add_has_level) begin // level exists
                                    if (curr_is_buy) begin
                                        bid_levels[curr_level] <= level_next;
                                    end
                                    else begin
                                        ask_levels[curr_level] <= level_next;
                                    end
                                    book_valid <= 1'b1;
                                end
                                else if (add_has_level) begin
                                    // new level
                                    if (curr_is_buy) begin
                                        bid_levels[curr_level] <= level_next;
                                        bid_level_count <= bid_level_count + 1'b1;
                                    end
                                    else begin
                                        ask_levels[curr_level] <= level_next;
                                        ask_level_count <= ask_level_count + 1'b1;
                                    end
                                    book_valid <= 1'b1;
                                end
                                else begin
                                    // slot has a different price, or this price isn't on a tick
                                    level_collision_count <= level_collision_count + 32'd1;
                                    book_lost <= 1'b1;
                                end

                                // L1, only from a level L2 really has (or a later delete can't find it and the top gets stuck)
                                if (add_has_level && curr_is_buy) begin
                                    if (curr_msg.price == top_bid_price) begin
                                        top_bid_shares <= level_data.total_shares + curr_msg.shares;
                                    end
                                    else if (curr_msg.price > top_bid_price) begin
                                        top_bid_price <= curr_msg.price;
                                        if (level_match) begin
                                            top_bid_shares <= level_data.total_shares + curr_msg.shares; 
                                        end
                                        else begin
                                            top_bid_shares <= curr_msg.shares; 
                                        end
                                    end
                                end

                                else if (add_has_level) begin
                                    if (curr_msg.price == top_ask_price) begin
                                        top_ask_shares <= level_data.total_shares + curr_msg.shares;
                                    end
                                    else if (curr_msg.price < top_ask_price) begin
                                        top_ask_price <= curr_msg.price;
                                        if (level_match) begin
                                            top_ask_shares <= level_data.total_shares + curr_msg.shares;
                                        end
                                        else begin
                                            top_ask_shares <= curr_msg.shares; 
                                        end
                                    end
                                end
                            end
                            else begin
                                overflow_count <= overflow_count + 32'd1;
                                book_lost <= 1'b1;
                            end
                        end

                        // E, D, X and U's delete half all take shares off a level
                        MSG_DEL, MSG_EXC, MSG_CXL, MSG_RPL: begin
                            // L3
                            book_mem[curr_bucket] <= bucket_next;

                            // L2
                            if (level_match) begin
                                if (curr_is_buy) begin
                                        bid_levels[curr_level] <= level_next;
                                    end
                                    else begin
                                        ask_levels[curr_level] <= level_next;
                                    end
                                if (level_data.order_count==16'd1 && order_left) begin
                                    if (curr_is_buy) begin
                                        bid_level_count <= bid_level_count - 1'b1;
                                    end
                                    else begin
                                        ask_level_count <= ask_level_count - 1'b1;
                                    end

                                    // the top level is gone
                                    if (curr_is_buy && curr_price==top_bid_price) begin
                                        rescan_is_buy <= 1'b1;
                                        if (bid_level_count == 1) begin
                                            // this side is empty now
                                            top_bid_price <= '0;
                                            top_bid_shares <= '0;
                                        end
                                        else begin
                                            walk_price <= tick_away(curr_price, 1'b1);
                                            walk_slot <= price_slot(tick_away(curr_price, 1'b1));
                                            walk_count <= '0;
                                            walk_crossed_dollar <= '0;
                                            rescan_best_price <= '0;
                                            rescan_best_shares <= '0;
                                            state <= WALK;
                                        end
                                    end
                                    else if (!curr_is_buy && curr_price==top_ask_price) begin
                                        rescan_is_buy <= '0;
                                        if (ask_level_count == 1) begin
                                            top_ask_price <= 32'hFFFFFFFF;
                                            top_ask_shares <= '0;
                                        end
                                        else begin
                                            walk_price <= tick_away(curr_price, 1'b0);
                                            walk_slot <= price_slot(tick_away(curr_price, 1'b0));
                                            walk_count <= '0;
                                            walk_crossed_dollar <= '0;
                                            rescan_best_price <= 32'hFFFFFFFF;
                                            rescan_best_shares <= '0;
                                            state <= WALK;
                                        end
                                    end
                                end
                                else begin
                                    // the level is still there, with fewer shares
                                    if (curr_is_buy && curr_price==top_bid_price) begin
                                        top_bid_shares <= level_data.total_shares - shares_removed;
                                    end
                                    else if (!curr_is_buy && curr_price==top_ask_price) begin
                                        top_ask_shares <= level_data.total_shares - shares_removed;
                                    end
                                end

                                book_valid <= !top_leaving; // WALK publishes once it has the new top
                            end
                            else begin
                                // order exists in L3 but the price doesn't have a level
                                level_collision_count <= level_collision_count + 32'd1;
                                book_lost <= 1'b1;
                            end
                        end

                        default: ;
                    endcase

                    // U's add half is done, so publish (even if the add overflowed, since the delete half changed the book)
                    if (rpl_pending) begin
                        rpl_pending <= '0;
                        book_valid <= 1'b1;
                    end

                    // U's delete half is done, so turn it into an add of the new order
                    if (curr_msg.msg_type == MSG_RPL) begin
                        curr_msg.msg_type <= MSG_ADD;
                        curr_msg.order_ref_num <= curr_msg.new_order_ref_num;
                        curr_msg.is_buy <= curr_is_buy; // U has no side, it keeps the old order's
                        curr_bucket <= hash_order_ref(curr_msg.new_order_ref_num);
                        rpl_pending <= 1'b1;

                        // trade_signal acts on book_valid, so it can't see the book halfway through a U
                        book_valid <= '0;
                    end
                end

                WALK: begin
                    rescan_best_price <= rescan_next_price;
                    rescan_best_shares <= rescan_next_shares;

                    if (walk_found) begin
                        if (rescan_is_buy) begin
                            top_bid_price <= walk_level.price;
                            top_bid_shares <= walk_level.total_shares;
                        end
                        else begin
                            top_ask_price <= walk_level.price;
                            top_ask_shares <= walk_level.total_shares;
                        end

                        // a U still has its add half to do, and that publishes
                        state <= rpl_pending ? READ_BUCKET : IDLE;
                        book_valid <= !rpl_pending;
                    end
                    else if (walk_count == LEVEL_ADDR_WIDTH'(NUM_LEVELS-1)) begin
                        if (!walk_crossed_dollar) begin
                            if (rescan_is_buy) begin
                                top_bid_price <= rescan_next_price;
                                top_bid_shares <= rescan_next_shares;
                            end
                            else begin
                                top_ask_price <= rescan_next_price;
                                top_ask_shares <= rescan_next_shares;
                            end
                            state <= rpl_pending ? READ_BUCKET : IDLE;
                            book_valid <= !rpl_pending;
                        end
                        else begin
                            rescan_index <= '0;
                            rescan_best_shares <= '0;
                            rescan_best_price <= rescan_is_buy ? 32'd0 : 32'hFFFFFFFF;
                            state <= RESCAN;
                        end
                    end
                    else begin
                        walk_price <= tick_away(walk_price, rescan_is_buy);
                        walk_slot <= price_slot(tick_away(walk_price, rescan_is_buy));
                        walk_count <= walk_count + 1'b1;
                        if ((tick_away(walk_price, rescan_is_buy) >= ONE_DOLLAR) != (walk_price >= ONE_DOLLAR)) begin
                            walk_crossed_dollar <= 1'b1;
                        end
                    end
                end

                RESCAN: begin
                    rescan_best_price <= rescan_next_price;
                    rescan_best_shares <= rescan_next_shares;

                    if (rescan_index == LEVEL_ADDR_WIDTH'(NUM_LEVELS-1)) begin
                        // rescan_next_*, not rescan_best_*, or the last slot never counts
                        if (rescan_is_buy) begin
                            top_bid_shares <= rescan_next_shares;
                            top_bid_price <= rescan_next_price;
                        end
                        else begin
                            top_ask_shares <= rescan_next_shares;
                            top_ask_price <= rescan_next_price;
                        end

                        state <= rpl_pending ? READ_BUCKET : IDLE;
                        book_valid <= !rpl_pending;
                    end

                    else begin
                        rescan_index <= rescan_index + 1'b1;
                    end
                end

                CLEAR: begin
                    book_mem[curr_bucket] <= '0;
                    bid_levels[curr_level] <= '0;
                    ask_levels[curr_level] <= '0;
                    curr_bucket <= curr_bucket + 1'b1;
                    curr_level <= curr_level + 1'b1;
                    if (curr_level == LEVEL_ADDR_WIDTH'(NUM_LEVELS-1)) begin
                        state <= IDLE;
                    end
                end

                default: begin
                    state <= IDLE;
                end
            endcase

            // after the case, so it beats whatever that state was doing
            if (start_over) begin
                state <= CLEAR;
                curr_bucket <= '0;
                curr_level <= '0;
                rpl_pending <= '0;
                book_valid <= '0;
                book_lost <= '0;
                book_from_open <= '0;
                bid_level_count <= '0;
                ask_level_count <= '0;
                top_bid_price <= '0;
                top_bid_shares <= '0;
                top_ask_price <= 32'hFFFFFFFF;
                top_ask_shares <= '0;
            end
        end
    end

    `ifdef SIM
        // the level each side's top says it is (sim only, an extra read port)
        level_t sva_bid_top_level;
        level_t sva_ask_top_level;
        always_comb begin
            sva_bid_top_level = level_t'(bid_levels[price_slot(top_bid_price)]);
            sva_ask_top_level = level_t'(ask_levels[price_slot(top_ask_price)]);
        end

        assert property(
            @(posedge clk) disable iff (!rst_n)
            (best_bid_price != '0 && best_ask_price != 32'hFFFFFFFF) |-> (best_ask_price > best_bid_price)
        ) else $error("book published a crossed market (bid is at or above ask - not possible)");
        // mid-U the top can move with no pulse yet (it gets published when the add half lands)
        assert property(
            @(posedge clk) disable iff (!rst_n)
            !$stable(best_ask_price) |-> (book_valid || rpl_pending || state == CLEAR)
        ) else $error("ask changed w/o book update");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            !$stable(best_bid_price) |-> (book_valid || rpl_pending || state == CLEAR)
        ) else $error("bid changed w/o book update");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            rpl_pending |-> (state != IDLE)
        ) else $error("another msg could get in between a U's delete and add halves");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            book_valid |-> !rpl_pending
        ) else $error("published a half-done U");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            $rose(symbol_trading) |-> $past(s_axis_tvalid && s_axis_tready && (s_axis_tdata.stock_locate == cfg_stock_locate)
                                            && (s_axis_tdata.msg_type == MSG_ACT || s_axis_tdata.msg_type == MSG_OPH))
        ) else $error("trading got unblocked by something other than an H/h for our symbol");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (bid_level_count <= (LEVEL_ADDR_WIDTH+1)'(NUM_LEVELS)) && (ask_level_count <= (LEVEL_ADDR_WIDTH+1)'(NUM_LEVELS))
        ) else $error("level count went past the ladder size (it wrapped below 0)");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            miss_count >= $past(miss_count)
        ) else $error("miss_count decremented somehow");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (book_lost && !start_over) |=> book_lost
        ) else $error("a lost order was forgotten without the book being cleared");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            $rose(book_from_open) |-> $past(s_axis_tvalid && s_axis_tready && s_axis_tdata.msg_type == MSG_SYS && s_axis_tdata.order_ref_num[63:56] == "S")
        ) else $error("book_from_open came from something other than an S 'S'");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            book_clearing |=> (!book_from_open || !book_clearing)
        ) else $error("a cleared book still says it's been there since the open");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (bid_level_count != '0 || top_bid_price == '0) && (ask_level_count != '0 || top_ask_price == 32'hFFFFFFFF)
        ) else $error("a side with no levels still has a top");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            book_valid |-> ($past(state) == UPDATE || $past(state) == WALK || $past(state) == RESCAN)
        ) else $error("published outside the states that finish a msg");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (book_valid && !book_lost && top_bid_price != '0) |->
                (sva_bid_top_level.valid && sva_bid_top_level.price == top_bid_price && sva_bid_top_level.total_shares == top_bid_shares)
        ) else $error("published a top bid that L2 doesn't have");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (book_valid && !book_lost && top_ask_price != 32'hFFFFFFFF) |->
                (sva_ask_top_level.valid && sva_ask_top_level.price == top_ask_price && sva_ask_top_level.total_shares == top_ask_shares)
        ) else $error("published a top ask that L2 doesn't have");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            ($past(state) == CLEAR && state != CLEAR) |-> (state == IDLE && bid_level_count == '0 && ask_level_count == '0
                && top_bid_price == '0 && top_ask_price == 32'hFFFFFFFF && !book_lost)
        ) else $error("CLEAR didn't leave an empty book");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            book_clearing |-> !s_axis_tready
        ) else $error("took a msg while clearing");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (state == CLEAR) |-> (curr_bucket == curr_level && (curr_level == '0 || ($past(state) == CLEAR && curr_level == $past(curr_level) + 1'b1)))
        ) else $error("CLEAR skipped an address");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            ($past(state) == CLEAR && state != CLEAR && !$past(start_over))
                |-> $past(curr_level) == LEVEL_ADDR_WIDTH'(NUM_LEVELS-1)
        ) else $error("CLEAR left before wiping every address");
    `endif

endmodule
