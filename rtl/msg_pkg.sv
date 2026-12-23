/* verilator lint_off UNUSEDSIGNAL */
/* verilator lint_off UNUSEDPARAM */

// what every module shares: the parsed msg, msg lengths, the book's entries, and the hash and ladder math
package msg_pkg;

    typedef enum logic[3:0]{
        MSG_NONE = 4'd0, // no msg or unrecognized type
        MSG_ADD = 4'd1, // add order (A, and F which is an A + MPID)
        MSG_EXC = 4'd2, // order execute (E, and C which is an E + execution price)
        MSG_DEL = 4'd3, // order delete (D)
        MSG_CXL = 4'd4, // order cancel (X), partial: the order shrinks but keeps its place in line
        MSG_RPL = 4'd5, // order replace (U): old order out, new ref in on the SAME side (loses its place in line)
        MSG_ACT = 4'd6, // stock trading action (H): symbol is trading / halted / paused / quotation only
        MSG_OPH = 4'd7, // operational halt (h): 1 market center (Nasdaq, BX or PSX) halted or resumed the symbol
        MSG_SYS = 4'd8 // system event (S): whole market (locate 0). its code @11 lands in order_ref_num[63:56]
    } msgtype_enum;

    typedef struct packed{
    // @N is the byte it comes from on the wire, but the order here is ours
    // rsvd fields pad to 32b for the C++ testbench, and new fields go on top so the old ones don't move
        logic[31:0] packet_cycle; // core cycle the first byte of this msg's packet arrived
        logic[31:0] ingress_cycle; // core cycle this msg's last byte arrived

        logic[7:0] rsvd3;
        logic[7:0] trading_state; // @19 'T' trading / 'H' halted / 'P' paused / 'Q' quotation only ('H')
        logic[7:0] market_code; // @19 'Q' Nasdaq / 'B' BX / 'X' PSX ('h')
        logic[7:0] op_halt_action; // @20 'H' halted / 'T' resumed ('h')

        logic[63:0] new_order_ref_num; // @19 new ref the order goes by after a replace ('U')

        logic[26:0] rsvd0;
        logic is_buy; // @19 1='B'=Buy, 0='S'=Sell
        msgtype_enum msg_type; // @0
        
        logic[15:0] rsvd1;
        logic[15:0] stock_locate; // @1 book array index
        
        logic[15:0] rsvd2;
        logic[47:0] timestamp; // @5 ns since 12am
        
        logic[63:0] order_ref_num; // @11 ('U': the OLD order, 'H'/'h': the symbol, 'S': event code in the top byte)
        logic[31:0] shares; // @20 shares to add ('A') / executed shares ('E') / cancelled shares ('X') / new total ('U' @27)
        logic[63:0] stock; // @24 8-char ASCII symbol ('A')
        logic[31:0] price; // @32 raw fixed-point (4 decimals implied) ('U': new price @31)
        logic[63:0] match_num; // @23 ('E')
    } msg_t; // 544b with padding (so every field starts on a 32-bit boundary)

    function automatic logic[5:0] msg_length(
        input logic[7:0] type_byte
    ); 
        case (type_byte)
            // bytes per type, from ITCH 5.0 spec section 1
            // needs EVERY type, even the ones we skip, or we lose our place. the longest is 50B ('I'), so 6b is enough

            // system / admin (skipped, except S, H and h which gate trading)
            "S": msg_length = 6'd12; // system event (used: the day's open)
            "R": msg_length = 6'd39; // stock directory
            "H": msg_length = 6'd25; // stock trading action (used: halts)
            "Y": msg_length = 6'd20; // reg SHO restriction
            "L": msg_length = 6'd26; // market participant position
            "V": msg_length = 6'd35; // MWCB decline level
            "W": msg_length = 6'd12; // MWCB status
            "K": msg_length = 6'd28; // IPO quoting period update
            "J": msg_length = 6'd35; // LULD auction collar
            "h": msg_length = 6'd21; // operational halt (used: halts)

            // the 7 book-changing types
            "A": msg_length = 6'd36; // add order
            "F": msg_length = 6'd40; // add order w/ MPID
            "E": msg_length = 6'd31; // order executed
            "C": msg_length = 6'd36; // order executed w/ price
            "X": msg_length = 6'd23; // order cancel (partial)
            "D": msg_length = 6'd19; // order delete
            "U": msg_length = 6'd35; // order replace

            // trades / auction / other (skipped)
            "P": msg_length = 6'd44; // trade (non-cross)
            "Q": msg_length = 6'd40; // cross trade
            "B": msg_length = 6'd19; // broken trade
            "I": msg_length = 6'd50; // NOII
            "N": msg_length = 6'd20; // retail price improvement indicator
            "O": msg_length = 6'd48; // DLCR price discovery

            default: msg_length = 6'd0; // not an ITCH 5.0 type (only happens if framing is already lost)
        endcase
    endfunction

    function automatic msgtype_enum decode_type(
        input logic[7:0] type_byte
    ); 
        case (type_byte)
            "A": decode_type = MSG_ADD;
            "F": decode_type = MSG_ADD; // an A plus an MPID, which we skip
            "E": decode_type = MSG_EXC;
            "C": decode_type = MSG_EXC; // an E plus a price, which doesn't move the book
            "D": decode_type = MSG_DEL;
            "X": decode_type = MSG_CXL;
            "U": decode_type = MSG_RPL;
            "H": decode_type = MSG_ACT; // halts
            "h": decode_type = MSG_OPH; // halts too (lowercase is its own type)
            "S": decode_type = MSG_SYS; // the day's open
            default: decode_type = MSG_NONE; // the other 13 types never matter to us
        endcase
    endfunction

    //

    typedef struct packed{
        logic[13:0] rsvd;
        logic valid; // slot occupied
        logic is_buy;
        logic[15:0] stock_locate;
        logic[31:0] price;
        logic[31:0] shares;
        logic[63:0] order_ref_num;
    } order_entry_t; // 160b
    
    localparam int ENTRIES_PER_BUCKET = 4; // all 4 come out in 1 read and get compared at once
    localparam int BOOK_ADDR_WIDTH = 10; // 1024 buckets
    localparam int NUM_BUCKETS = 1 << BOOK_ADDR_WIDTH;
    localparam int BOOK_CAP = NUM_BUCKETS * ENTRIES_PER_BUCKET; // 4096 live orders

    typedef order_entry_t[ENTRIES_PER_BUCKET-1:0] bucket_t; // 640b per bucket

    function automatic logic[BOOK_ADDR_WIDTH-1:0] hash_order_ref(
        input logic[63:0] order_ref
    );
        logic[15:0] folded;
        // XOR fold, so all 64 bits of the ref count
        folded = order_ref[15:0]
                 ^ order_ref[31:16]
                 ^ order_ref[47:32]
                 ^ order_ref[63:48];
        
        hash_order_ref = folded[BOOK_ADDR_WIDTH-1:0];
    endfunction

    //

    typedef struct packed{
        logic[13:0] rsvd;
        logic valid; // level is occupied
        logic[15:0] order_count; // num of orders at this level
        logic[31:0] total_shares; // sum of shares across the orders
        logic[31:0] price; // price represented by this level
    } level_t; // 96b

    localparam int LEVEL_ADDR_WIDTH = 10;
    localparam int NUM_LEVELS = 1 << LEVEL_ADDR_WIDTH;

    // a price's ladder slot, by tick
    // from $1 up prices are whole pennies (multiples of 4*25), so the low 2 bits are always 0 and get dropped
    // 25 is odd, so any 1024 pennies in a row still land in 1024 different slots
    // under $1 the tick is $0.0001, so the price is the index
    // 2 prices only share a slot if they're 1024 ticks apart ($10.24 from $1 up)
    localparam logic[31:0] ONE_DOLLAR = 32'd10000; // 4 implied decimals
    localparam logic[31:0] PENNY = 32'd100; // the tick from $1 up
    localparam logic[31:0] SUB_PENNY = 32'd1; // the tick under $1 ($0.0001)

    function automatic logic[LEVEL_ADDR_WIDTH-1:0] price_slot(
        input logic[31:0] price
    );
        if (price >= ONE_DOLLAR) begin
            price_slot = price[LEVEL_ADDR_WIDTH+1:2];
        end
        else begin
            price_slot = price[LEVEL_ADDR_WIDTH-1:0];
        end
    endfunction

    // the next price a level could be at, 1 tick further from the top (bids walk down, asks walk up)
    function automatic logic[31:0] tick_away(
        input logic[31:0] price,
        input logic is_buy
    );
        if (is_buy) begin
            tick_away = (price > ONE_DOLLAR) ? price - PENNY : price - SUB_PENNY;
        end
        else begin
            tick_away = (price >= ONE_DOLLAR) ? price + PENNY : price + SUB_PENNY;
        end
    endfunction

    // a price the ladder can't hold: between 2 pennies from $1 up, where WALK would step right past it
    // pennies are multiples of 4 and half pennies aren't, so 2 bits catch the SEC's $0.005 tick (Nov 2027)
    function automatic logic off_tick(
        input logic[31:0] price
    );
        off_tick = (price >= ONE_DOLLAR) && (price[1:0] != 2'd0);
    endfunction

    // Vivado only sees a RAM in plain logic[W-1:0] mem[DEPTH], so the structs need flat widths
    localparam int BUCKET_BITS = $bits(bucket_t); // 640b
    localparam int LEVEL_BITS = $bits(level_t); // 96b

endpackage
