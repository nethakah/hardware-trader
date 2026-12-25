/*
rm -rf obj_dir
verilator --cc --exe --build -j 0 --assert +define+SIM --top-module top rtl/msg_pkg.sv rtl/skid_buffer.sv rtl/async_fifo.sv rtl/moldudp_deframer.sv rtl/itch_parser.sv rtl/order_book.sv rtl/trade_signal.sv rtl/risk_gate.sv rtl/top_csr.sv rtl/top.sv tb/tb_top.cpp
./obj_dir/Vtop
*/

#include "Vtop.h"
#include <verilated.h>
#include <cstdio>
#include <cstdint>
#include "contracts.hpp"
#include "itch_messages.hpp"
#include <cstdlib>

static int failures = 0;
static constexpr int DMA_PERIOD = 20;
static constexpr int CORE_PERIOD = 13;
static constexpr int RESET_UNITS = DMA_PERIOD * 5; // scale off slower clk
static constexpr uint32_t BID_EMPTY = 0;
static constexpr uint32_t ASK_EMPTY = 0xFFFFFFFF;
static constexpr uint32_t REG_CONTROL = 0x00;
static constexpr uint32_t REG_TRIGGER_PRICE = 0x04;
static constexpr uint32_t REG_ORDER_SHARES = 0x08;
static constexpr uint32_t REG_SPREAD_MAX = 0x0C;
static constexpr uint32_t REG_SIZE_MIN = 0x10;
static constexpr uint32_t REG_STOCK_LOCATE = 0x14;
static constexpr uint32_t REG_SIDE = 0x18;
static constexpr uint32_t REG_COMMIT = 0x1C;
static constexpr uint32_t REG_FIRE_LATENCY = 0x4C;
static constexpr uint32_t REG_LATENCY_MIN = 0x50;
static constexpr uint32_t REG_LATENCY_MAX = 0x54;
static constexpr uint32_t REG_PACKET_LATENCY = 0x58;
static constexpr uint32_t REG_SYMBOL_STATE = 0x5C;

static constexpr uint32_t REG_BEST_BID_PRICE = 0x20;
static constexpr uint32_t REG_BEST_ASK_PRICE = 0x28;
static constexpr uint32_t REG_BEST_ASK_SHARES = 0x2C;
static constexpr uint32_t REG_PACKET_COUNT = 0x38;
static constexpr uint32_t REG_MISS_COUNT = 0x40;
static constexpr uint32_t REG_BEST_BID_SHARES = 0x24;
static constexpr uint32_t REG_DUP_COUNT = 0x60;
static constexpr uint32_t REG_MSG_ERROR_COUNT = 0x64;
static constexpr uint32_t REG_RESTART = 0x68;
static constexpr uint32_t REG_SNAPSHOT = 0x6C;
static constexpr uint32_t REG_POSITION = 0x70;
static constexpr uint32_t REG_MAX_POSITION = 0x74;
static constexpr uint32_t REG_MAX_SHARES = 0x78;
static constexpr uint32_t REG_PRICE_BAND = 0x7C;
static constexpr uint32_t REG_MAX_ORDERS = 0x84;
static constexpr uint32_t REG_BLOCKED_COUNT = 0x8C;
static constexpr uint32_t REG_BLOCK_REASON = 0x90;
static constexpr uint32_t REG_SENT_BUYS = 0x94;

static uint64_t sim_time = 0;

static void check(uint64_t actual, uint64_t expected, const char *name){
    REQUIRES(name != nullptr);
    //
    
    if (actual != expected){
        std::printf("FAIL %-34s got: 0x%llx, expected: 0x%llx\n",
                    name, (unsigned long long)actual, (unsigned long long)expected);
        failures++;
    }
}

static void tick(Vtop *dut){
    REQUIRES(dut != nullptr);
    //

    sim_time++;
    int dma_phase = sim_time % DMA_PERIOD;
    int core_phase = sim_time % CORE_PERIOD;

    if (dma_phase == 0) dut->dma_clk = 1; // rising
    else if (dma_phase == DMA_PERIOD/2) dut->dma_clk = 0; // falling
    if (core_phase == 0) dut->core_clk = 1; // rising
    else if (core_phase == CORE_PERIOD/2) dut->core_clk = 0; // falling
    // period/2 because 2 edges per period

    dut->eval();
}

static bool dma_rising(){
    return (sim_time % DMA_PERIOD) == 0;
}
static bool core_rising(){
    return (sim_time % CORE_PERIOD) == 0;
}

static void reset(Vtop *dut){
    REQUIRES(dut != nullptr);
    //

    dut->dma_clk = 0;
    dut->core_clk = 0;
    dut->dma_rst_n = 0;
    dut->core_rst_n = 0;
    dut->s_axis_tdata = 0;
    dut->s_axis_tvalid = 0;
    dut->s_axis_tlast = 0;
    
    dut->s_axi_awvalid = 0;
    dut->s_axi_wvalid = 0;
    dut->s_axi_bready = 0;
    dut->s_axi_arvalid = 0;
    dut->s_axi_rready = 0;
    dut->s_axi_wstrb = 0xF;
    
    for (int i = 0; i < RESET_UNITS; i++){
        tick(dut);
    }
    dut->dma_rst_n = 1;
    dut->core_rst_n = 1;
    for (int i = 0; i < RESET_UNITS; i++){
        tick(dut);
    }

    //
    ENSURES(dut->best_bid_price == BID_EMPTY);
    ENSURES(dut->best_ask_price == ASK_EMPTY);
}

static void wait_book_ready(Vtop *dut);

static Vtop *fresh_dut(){
    Vtop *dut = new Vtop;
    sim_time = 0; // same clock phase every run, so 2 runs line up cycle for cycle
    reset(dut);
    wait_book_ready(dut);
    return dut;
}

static void axi_write(
    Vtop *dut,
    uint32_t addr,
    uint32_t data,
    int max_time = CORE_PERIOD*100
){
    REQUIRES(dut != nullptr);
    REQUIRES(dut->core_rst_n==1);
    //

    dut->s_axi_awaddr = addr & 0xFF;
    dut->s_axi_awvalid = 1;
    dut->s_axi_wdata = data;
    dut->s_axi_wstrb = 0xF;
    dut->s_axi_wvalid = 1;
    dut->s_axi_bready = 1;

    bool aw_done = false;
    bool w_done = false;
    bool b_done = false;

    for (int i = 0; i < max_time; i++){
        tick(dut);
        if (core_rising()){
            if (!aw_done && dut->s_axi_awready){
                aw_done = true;
            }
            if (!w_done && dut->s_axi_wready){
                w_done = true;
            }
            if (dut->s_axi_bvalid){
                b_done = true;
            }
        }

        if (aw_done) dut->s_axi_awvalid = 0;
        if (w_done) dut->s_axi_wvalid = 0;
        if (b_done) break;
    }
    dut->s_axi_awvalid = 0;
    dut->s_axi_wvalid = 0;

    for (int i = 0; i < CORE_PERIOD*2; i++){
        tick(dut);
    }
    dut->s_axi_bready = 0;
    
    if (!b_done){
        std::printf("FAILED: tried to write to CSR (0x%02x) but never got a response\n", addr);
        failures++;
    }
}

static uint32_t axi_read(
    Vtop *dut,
    uint32_t addr,
    int max_time = CORE_PERIOD*100
){
    REQUIRES(dut != nullptr);
    REQUIRES(dut->core_rst_n == 1);
    //

    dut->s_axi_araddr = addr & 0xFF;
    dut->s_axi_arvalid = 1;
    dut->s_axi_rready = 1;
    uint32_t sample = 0;
    bool ar_done = false;
    bool r_done = false;

    for (int i = 0; i < max_time; i++){
        tick(dut);
        if (core_rising()){
            if (!ar_done && dut->s_axi_arready){
                ar_done = true;
            }
            if (dut->s_axi_rvalid){
                sample = dut->s_axi_rdata;
                r_done = true;
            }
        }

        if (ar_done) dut->s_axi_arvalid = 0;
        if (r_done) break;
    }

    dut->s_axi_arvalid = 0;
    for (int i = 0; i < CORE_PERIOD*2; i++){
        tick(dut);
    }
    dut->s_axi_rready = 0;

    if (!r_done){
        std::printf("FAILED: tried to read from CSR (0x%02x) but it never returned data\n", addr);
        failures++;
    }
    
    return sample;
}

// status registers hold what they were at the last snapshot
static uint32_t read_status(Vtop *dut, uint32_t addr){
    axi_write(dut, REG_SNAPSHOT, 1);
    return axi_read(dut, addr);
}

// software has to wait out the book's clear after a reset or a symbol switch before data can get in
static void wait_book_ready(Vtop *dut){
    REQUIRES(dut != nullptr);
    //

    for (int i = 0; i < 100; i++){
        if ((read_status(dut, REG_SYMBOL_STATE) & (1u << 11)) == 0){
            return;
        }
        for (int t = 0; t < CORE_PERIOD*50; t++){
            tick(dut);
        }
    }
    std::printf("FAILED: the book never finished clearing\n");
    failures++;
}

static void preload(
    Vtop *dut,
    bool armed,
    bool side,
    uint32_t trigger_price,
    uint32_t order_shares,
    uint32_t spread_max,
    uint32_t size_min
){
    REQUIRES(dut != nullptr);
    //

    axi_write(dut, REG_STOCK_LOCATE, 1);
    axi_write(dut, REG_TRIGGER_PRICE, trigger_price);
    axi_write(dut, REG_ORDER_SHARES, order_shares);
    axi_write(dut, REG_SPREAD_MAX, spread_max);
    axi_write(dut, REG_SIZE_MIN, size_min);
    axi_write(dut, REG_SIDE, side ? 1 : 0);
    // risk limits wide open, the tests about them set their own
    axi_write(dut, REG_POSITION, 0);
    axi_write(dut, REG_MAX_POSITION, 0xFFFFFFFF);
    axi_write(dut, REG_MAX_SHARES, 0xFFFFFFFF);
    axi_write(dut, REG_PRICE_BAND, 0xFFFFFFFF);
    axi_write(dut, REG_MAX_ORDERS, 0xFFFFFFFF);
    axi_write(dut, REG_COMMIT, 1);
    wait_book_ready(dut);
    axi_write(dut, REG_CONTROL, armed ? 0x1 : 0x0);
}

static void push_byte(
    Vtop *dut,
    uint8_t b,
    bool last,
    int max_time = DMA_PERIOD*50
){
    REQUIRES(dut != nullptr);
    REQUIRES(dut->dma_rst_n == 1);
    //

    dut->s_axis_tdata = b;
    dut->s_axis_tlast = last ? 1 : 0;
    dut->s_axis_tvalid = 1;

    for (int i = 0; i < max_time; i++){
        tick(dut);
        if (dma_rising() && dut->s_axis_tready){
            tick(dut);
            dut->s_axis_tvalid = 0;
            return;
        }
    }

    std::printf("FAILED: the byte was not accepted by the DMA interface");
    failures++;
}

static void push_packet(
    Vtop *dut,
    const uint8_t *packet,
    size_t len,
    int drain_time = CORE_PERIOD*400
){
    REQUIRES(dut != nullptr);
    REQUIRES(packet != nullptr);
    REQUIRES(len > 0);
    //

    size_t byte_index = 0;
    dut->s_axis_tvalid = 1; // hold tvalid high for entire packet to make sure no gaps works
    dut->s_axis_tdata = packet[0];
    dut->s_axis_tlast = (len==1);

    for (int t = 0; t < DMA_PERIOD*50*(int)len; t++){
        tick(dut);
        if (dma_rising() && dut->s_axis_tready){
            byte_index++;
            if (byte_index >= len){
                break;
            }
            dut->s_axis_tdata = packet[byte_index];
            dut->s_axis_tlast = (byte_index == len - 1);
        }
    }
    dut->s_axis_tvalid = 0;
    if (len > byte_index){
        std::printf("FAILED: was only able to accept %zu / %zu B\n", byte_index, len);
        failures++;
    }
    for (int t = 0; t < drain_time; t++){
        tick(dut);
    }

    // for (int i = 0; i < len; i++){
    //     push_byte(dut, packet[i], i==len-1);
    // }
    // dut->s_axis_tvalid = 0;

    // for (int i = 0; i < drain_time; i++){
    //     tick(dut);
    // }
}

// 1 packet with an H for locate 1, like the pre-open H spin on a real day
// (the book won't let us trade until it sees an H 'T')
// the opening S 'S' goes in front of it with the seq before (the book also has to have been there since the open)
static void push_trading_state(Vtop *dut, uint64_t sequence, char trading_state, bool with_open = true){
    REQUIRES(dut != nullptr);
    //

    TradingAction act;
    act.stock_locate = 1;
    act.tracking_num = 0;
    act.timestamp = 500;
    act.stock = "AAPL";
    act.trading_state = trading_state;
    act.reason = "";

    uint8_t itch_act[TRADING_ACTION_LEN];
    build_trading_action(itch_act, act);

    uint8_t packet[64]; // 20B header + (2+12)B S + (2+25)B H = 61B
    size_t n = MOLD_HEADER_LEN;
    if (with_open){
        uint8_t itch_s[SYSTEM_EVENT_LEN];
        build_system_event(itch_s, 'S', 400);
        n += build_mold_msg(&packet[n], itch_s, SYSTEM_EVENT_LEN);
    }
    n += build_mold_msg(&packet[n], itch_act, TRADING_ACTION_LEN);
    build_mold_header(&packet[0], with_open ? sequence - 1 : sequence, with_open ? 2 : 1);
    push_packet(dut, packet, n);
}

// reset to baselines works
static void test_reset(){
    std::printf("TEST1: resets to empty book\n");
    Vtop *dut = fresh_dut();

    check(dut->best_bid_price, BID_EMPTY, "bid at baseline");
    check(dut->best_ask_price, ASK_EMPTY, "ask at baseline");
    check(dut->packet_count, 0, "packet_count = 0");
    check(dut->gap_count, 0, "gap_count = 0");
    check(dut->fire_count, 0, "fire_count = 0");
    check(dut->miss_count, 0, "miss_count = 0");
    check(dut->overflow_count, 0, "overflow_count = 0");
    check(dut->symbol_trading, 0, "not allowed to trade until an H 'T'");

    dut->final();
    delete dut;
}

// check MoldUDP64 packet with 2 Add orders goes in and book shows both sides
static void test_end2end_book(){
    std::printf("TEST2: on raw packet input, order book state outputs accordingly\n");
    Vtop *dut = fresh_dut();
    axi_write(dut, REG_STOCK_LOCATE, 1);
    axi_write(dut, REG_COMMIT, 1);
    wait_book_ready(dut);

    OrderAdd bid;
    bid.stock_locate  = 1;
    bid.tracking_num  = 1;
    bid.timestamp = 1000;
    bid.order_ref_num = 100;
    bid.is_buy = true;
    bid.shares = 500;
    bid.stock = "AAPL";
    bid.price = 0x01020304;

    OrderAdd ask;
    ask.stock_locate = 1;
    ask.tracking_num = 2;
    ask.timestamp = 2000;
    ask.order_ref_num = 200;
    ask.is_buy = false;
    ask.shares = 300;
    ask.stock = "AAPL";
    ask.price = 0x05060708;

    uint8_t itch_bid[ORDER_ADD_LEN];
    uint8_t itch_ask[ORDER_ADD_LEN];
    build_order_add(itch_bid, bid);
    build_order_add(itch_ask, ask);

    uint8_t packet[128];
    size_t n = 0;
    build_mold_header(&packet[0], 1000, 2);
    n = MOLD_HEADER_LEN;
    n += build_mold_msg(&packet[n], itch_bid, ORDER_ADD_LEN);
    n += build_mold_msg(&packet[n], itch_ask, ORDER_ADD_LEN);

    push_packet(dut, packet, n);
    check(dut->best_bid_price, 0x01020304, "best bid from raw bytes");
    check(dut->best_ask_price, 0x05060708, "best ask from raw bytes");
    check(dut->best_bid_shares, 500, "best bid shares");
    check(dut->best_ask_shares, 300, "best ask shares");
    check(dut->packet_count, 1, "packet_count = 1");
    check(dut->gap_count, 0, "no gaps");
    check(dut->sequence_num, 1000, "seq num");
    check(dut->spread, 0x04040404, "spread computed");
    check(dut->miss_count, 0, "no misses");
    check(dut->overflow_count, 0, "no overflow");
    check(dut->level_collision_count, 0, "no L2 level collisions");

    dut->final();
    delete dut;
}

// check raw packets in one side and fired order on other side
static void test_end2end_fire(){
    std::printf("TEST3: on raw packet input, order fires accordingly\n");
    Vtop *dut = fresh_dut();

    preload(dut, true, true, 1230500, 100, 1000, 50);
    // buy 100 shares if ask is 123.05 or better

    // the morning H for our symbol (seq 999 so the 1000 packet below has no gap)
    push_trading_state(dut, 999, 'T');

    OrderAdd bid;
    bid.stock_locate  = 1;
    bid.tracking_num  = 1;
    bid.timestamp = 1000;
    bid.order_ref_num = 100;
    bid.is_buy = true;
    bid.shares = 500;
    bid.stock = "AAPL";
    bid.price = 1230000;

    OrderAdd ask;
    ask.stock_locate = 1;
    ask.tracking_num = 2;
    ask.timestamp = 2000;
    ask.order_ref_num = 200;
    ask.is_buy = false;
    ask.shares = 300;
    ask.stock = "AAPL";
    ask.price = 1230500;

    uint8_t itch_bid[ORDER_ADD_LEN];
    uint8_t itch_ask[ORDER_ADD_LEN];
    build_order_add(itch_bid, bid);
    build_order_add(itch_ask, ask);

    uint8_t packet[128];
    size_t n = 0;
    build_mold_header(&packet[0], 1000, 2);
    n = MOLD_HEADER_LEN;
    n += build_mold_msg(&packet[n], itch_bid, ORDER_ADD_LEN);
    n += build_mold_msg(&packet[n], itch_ask, ORDER_ADD_LEN);

    push_packet(dut, packet, n);
    check(dut->fire_count, 1, "1 fire");
    check(dut->order_side, 1, "buy side");
    check(dut->order_price, 1230500, "order has our limit");
    check(dut->order_shares, 100, "order has preloaded size");

    uint32_t decision = read_status(dut, REG_FIRE_LATENCY);
    check(decision, 8, "still 8 cycles, speed is the whole point");
    uint32_t ingest = read_status(dut, REG_PACKET_LATENCY);
    std::printf("\ndecision latency: %u cycles (%.1f ns) (pipeline reaction)\n", 
                (unsigned)decision, decision*3.476);
    std::printf("\ningest latency: %u cycles (%.1f ns) (including 96-byte ingest at testbench's DMA rate)\n", 
                (unsigned)ingest, ingest*3.476);

    dut->final();
    delete dut;
}

// push 2 packets w sequence jumps
static void test_gap_detection(){
    std::printf("TEST4: sequence gap detected from end to end of pipeline\n");
    Vtop *dut = fresh_dut();
    axi_write(dut, REG_STOCK_LOCATE, 1);
    axi_write(dut, REG_COMMIT, 1);
    wait_book_ready(dut);

    OrderDelete del;
    del.stock_locate = 1;
    del.tracking_num = 1;
    del.timestamp = 1000;
    del.order_ref_num = 987;

    uint8_t itch_del[ORDER_DELETE_LEN];
    build_order_delete(itch_del, del);

    uint64_t seq[2] = {1000, 1005};
    for (int i = 0; i < 2; i++){
        uint8_t packet[128];
        size_t n = 0;
        build_mold_header(&packet[0], seq[i], 2);
        n = MOLD_HEADER_LEN;
        n += build_mold_msg(&packet[n], itch_del, ORDER_DELETE_LEN);
        n += build_mold_msg(&packet[n], itch_del, ORDER_DELETE_LEN);
        push_packet(dut, packet, n);
    }

    check(dut->packet_count, 2, "2 packets");
    check(dut->gap_count, 3, "1005 - 1002 = 3 messages lost");
    check(dut->miss_count, 4, "4 misses on unknown orders");

    dut->final();
    delete dut;
}

static void test_kill_switch(){
    std::printf("TEST5: kill switch blocks fires immediately end to end of pipeline\n");
    Vtop *dut = fresh_dut();

    preload(dut, false, true, 1230500, 100, 1000, 50); // disarmed
    push_trading_state(dut, 999, 'T'); // so the kill switch is the ONLY reason nothing fires

    OrderAdd bid;
    bid.stock_locate  = 1;
    bid.tracking_num  = 1;
    bid.timestamp = 1000;
    bid.order_ref_num = 100;
    bid.is_buy = true;
    bid.shares = 500;
    bid.stock = "AAPL";
    bid.price = 1230000;

    OrderAdd ask;
    ask.stock_locate = 1;
    ask.tracking_num = 2;
    ask.timestamp = 2000;
    ask.order_ref_num = 200;
    ask.is_buy = false;
    ask.shares = 300;
    ask.stock = "AAPL";
    ask.price = 1230500;

    uint8_t itch_bid[ORDER_ADD_LEN];
    uint8_t itch_ask[ORDER_ADD_LEN];
    build_order_add(itch_bid, bid);
    build_order_add(itch_ask, ask);

    uint8_t packet[128];
    size_t n = 0;
    build_mold_header(&packet[0], 1000, 2);
    n = MOLD_HEADER_LEN;
    n += build_mold_msg(&packet[n], itch_bid, ORDER_ADD_LEN);
    n += build_mold_msg(&packet[n], itch_ask, ORDER_ADD_LEN);

    push_packet(dut, packet, n);
    check(dut->best_ask_price, 1230500, "book updated still");
    check(dut->fire_count, 0, "nothing fired");

    dut->final();
    delete dut;
}

// appends one skip-type msg (random body) to a packet, returns bytes written
static size_t add_skip_msg(uint8_t *dest, char type){
    REQUIRES(dest != nullptr);
    //

    for (size_t i = 0; i < NUM_SKIP_TYPES; i++){
        if (SKIP_TYPES[i].type == type){
            uint8_t msg[ITCH_MAX_MSG_LEN];
            build_skip_msg(msg, SKIP_TYPES[i]);
            return build_mold_msg(dest, msg, (uint16_t)SKIP_TYPES[i].len);
        }
    }
    ASSERT(false); // not a skip type
    return 0;
}

// packets that look like real data: non-book msgs mixed in, another symbol, and all 7 book types
// (A, F, E, C, X, D in the 1st packet, U in the 2nd), with an E and a U that each empty a top level
static void test_real_mix_packet(){
    std::printf("TEST6: packets with a real-day mix of msg types end to end\n");
    Vtop *dut = fresh_dut();
    axi_write(dut, REG_STOCK_LOCATE, 1);
    axi_write(dut, REG_COMMIT, 1);
    wait_book_ready(dut);
    srand(4242); // skip msg bodies are random; fixed seed so a failure reproduces

    OrderAdd bid;
    bid.stock_locate = 1;
    bid.tracking_num = 1;
    bid.timestamp = 1000;
    bid.order_ref_num = 100;
    bid.is_buy = true;
    bid.shares = 500;
    bid.stock = "AAPL";
    bid.price = 1230000;

    OrderAdd bid2 = bid; // 2nd level down
    bid2.order_ref_num = 300;
    bid2.shares = 100;
    bid2.price = 1229900;

    OrderAdd ask = bid; // comes in as an F
    ask.order_ref_num = 200;
    ask.is_buy = false;
    ask.shares = 300;
    ask.price = 1230500;

    OrderAdd other = bid; // different symbol, would be the best bid if it counted
    other.stock_locate = 2;
    other.order_ref_num = 400;
    other.shares = 999;
    other.price = 1240000;

    OrderCancel cxl; // 500 -> 300 on the best bid
    cxl.stock_locate = 1;
    cxl.tracking_num = 3;
    cxl.timestamp = 3000;
    cxl.order_ref_num = 100;
    cxl.cancelled_shares = 200;

    OrderExecutedPrice exc_price; // 300 -> 200 on the ask, at a price that isn't the order's
    exc_price.stock_locate = 1;
    exc_price.tracking_num = 4;
    exc_price.timestamp = 4000;
    exc_price.order_ref_num = 200;
    exc_price.shares = 100;
    exc_price.match_num = 1;
    exc_price.printable = true;
    exc_price.exec_price = 1230400;

    OrderExecuted exc; // fills the rest of the best bid, so the top level empties and rescans
    exc.stock_locate = 1;
    exc.tracking_num = 5;
    exc.timestamp = 5000;
    exc.order_ref_num = 100;
    exc.shares = 300;
    exc.match_num = 2;

    TradingAction act; // our symbol is trading
    act.stock_locate = 1;
    act.tracking_num = 7;
    act.timestamp = 500;
    act.stock = "AAPL";
    act.trading_state = 'T';
    act.reason = "";

    OperationalHalt bx_halt; // BX halted our symbol, which doesn't stop trading on Nasdaq
    bx_halt.stock_locate = 1;
    bx_halt.tracking_num = 8;
    bx_halt.timestamp = 4500;
    bx_halt.stock = "AAPL";
    bx_halt.market_code = 'B';
    bx_halt.action = 'H';

    OrderReplace rpl; // moves the ask (the F, 200 left after the C) to a new price and size under a new ref
    rpl.stock_locate = 1;
    rpl.tracking_num = 6;
    rpl.timestamp = 6000;
    rpl.orig_order_ref_num = 200;
    rpl.new_order_ref_num = 500;
    rpl.shares = 250;
    rpl.price = 1230300;

    uint8_t a_bid[ORDER_ADD_LEN];
    uint8_t a_bid2[ORDER_ADD_LEN];
    uint8_t f_ask[ORDER_ADD_MPID_LEN];
    uint8_t a_other[ORDER_ADD_LEN];
    uint8_t x_msg[ORDER_CANCEL_LEN];
    uint8_t c_msg[ORDER_EXECUTED_PRICE_LEN];
    uint8_t e_msg[ORDER_EXECUTED_LEN];
    uint8_t u_msg[ORDER_REPLACE_LEN];
    uint8_t h_msg[TRADING_ACTION_LEN];
    uint8_t oph_msg[OPERATIONAL_HALT_LEN];
    build_order_add(a_bid, bid);
    build_order_add(a_bid2, bid2);
    build_order_add_mpid(f_ask, ask, "GSCO");
    build_order_add(a_other, other);
    build_order_cancel(x_msg, cxl);
    build_order_executed_price(c_msg, exc_price);
    build_order_executed(e_msg, exc);
    build_order_replace(u_msg, rpl);
    build_trading_action(h_msg, act);
    build_operational_halt(oph_msg, bx_halt);

    // 512B is plenty: 20B header + 14 msgs, the longest being 2+50
    uint8_t packet[512];
    size_t n = MOLD_HEADER_LEN;
    uint8_t s_open[SYSTEM_EVENT_LEN];
    build_system_event(s_open, 'O', 100);
    n += build_mold_msg(&packet[n], s_open, SYSTEM_EVENT_LEN);
    n += add_skip_msg(&packet[n], 'R'); // stock directory
    n += build_mold_msg(&packet[n], a_bid, ORDER_ADD_LEN);
    n += build_mold_msg(&packet[n], h_msg, TRADING_ACTION_LEN);
    n += build_mold_msg(&packet[n], f_ask, ORDER_ADD_MPID_LEN);
    n += build_mold_msg(&packet[n], a_bid2, ORDER_ADD_LEN);
    n += build_mold_msg(&packet[n], a_other, ORDER_ADD_LEN);
    n += add_skip_msg(&packet[n], 'P'); // trade vs a hidden order
    n += build_mold_msg(&packet[n], x_msg, ORDER_CANCEL_LEN);
    n += add_skip_msg(&packet[n], 'I'); // NOII, the longest msg
    n += build_mold_msg(&packet[n], c_msg, ORDER_EXECUTED_PRICE_LEN);
    n += build_mold_msg(&packet[n], oph_msg, OPERATIONAL_HALT_LEN); // lowercase h is its own type
    n += build_mold_msg(&packet[n], e_msg, ORDER_EXECUTED_LEN);
    n += add_skip_msg(&packet[n], 'L'); // market participant position
    build_mold_header(&packet[0], 5000, 14); // 14 msgs total, book or not

    // the E triggers a ~1024 cycle rescan, so drain long enough for that
    push_packet(dut, packet, n, CORE_PERIOD * 2000);

    check(dut->best_bid_price, 1229900, "2nd level promoted after the top emptied");
    check(dut->best_bid_shares, 100, "its shares");
    check(dut->best_ask_price, 1230500, "F landed as the ask");
    check(dut->best_ask_shares, 200, "300 - 100 from the C");
    check(dut->miss_count, 0, "every E/C/X found its order");
    check(dut->overflow_count, 0, "no overflow");
    check(dut->packet_count, 1, "1 packet");
    check(dut->gap_count, 0, "no gaps");

    // 2nd packet picks up right where the 1st left off (seq 5000 + 14 msgs = 5014)
    uint8_t packet2[128]; // 20B header + (2+35)B U + (2+44)B P = 103B
    size_t n2 = MOLD_HEADER_LEN;
    n2 += build_mold_msg(&packet2[n2], u_msg, ORDER_REPLACE_LEN);
    n2 += add_skip_msg(&packet2[n2], 'P'); // trade vs a hidden order
    build_mold_header(&packet2[0], 5014, 2);

    // the U's delete half empties the top ask level (rescan), so same long drain
    push_packet(dut, packet2, n2, CORE_PERIOD * 2000);

    check(dut->best_ask_price, 1230300, "U moved the ask to its new price");
    check(dut->best_ask_shares, 250, "U's new total");
    check(dut->best_bid_price, 1229900, "bid side untouched by the U");
    check(dut->miss_count, 0, "U found its order");
    check(dut->packet_count, 2, "2 packets");
    check(dut->gap_count, 0, "no gap between the 2 packets");
    check(dut->symbol_trading, 1, "H 'T' allowed trading, the BX halt didn't block it");

    dut->final();
    delete dut;
}

// H/h end to end: nothing fires until H 'T', H 'H' and a Nasdaq h stop fires, a BX h doesn't
// every packet adds a new ask that would fire on its own (at or under our 1230500 trigger)
static void test_halts_end2end(){
    std::printf("TEST7: halts gate fires end to end (blocked until H 'T', H 'H' and Nasdaq h block, BX h doesn't)\n");
    Vtop *dut = fresh_dut();

    preload(dut, true, true, 1230500, 100, 1000, 50); // buy 100 if the ask is 123.05 or better

    OrderAdd bid;
    bid.stock_locate = 1;
    bid.tracking_num = 1;
    bid.timestamp = 1000;
    bid.order_ref_num = 100;
    bid.is_buy = true;
    bid.shares = 500;
    bid.stock = "AAPL";
    bid.price = 1230000;

    OrderAdd ask = bid;
    ask.is_buy = false;
    ask.shares = 300;

    TradingAction act;
    act.stock_locate = 1;
    act.tracking_num = 2;
    act.timestamp = 2000;
    act.stock = "AAPL";
    act.reason = "";

    OperationalHalt oph;
    oph.stock_locate = 1;
    oph.tracking_num = 3;
    oph.timestamp = 3000;
    oph.stock = "AAPL";

    uint8_t a_msg[ORDER_ADD_LEN];
    uint8_t h_msg[TRADING_ACTION_LEN];
    uint8_t oph_msg[OPERATIONAL_HALT_LEN];
    uint8_t packet[256]; // 20B header + up to 4 msgs of at most 2+36B
    size_t n;

    // 1) seq 0: the open, bid + ask that would fire, but no H yet
    n = MOLD_HEADER_LEN;
    uint8_t s_msg[SYSTEM_EVENT_LEN];
    build_system_event(s_msg, 'S', 400);
    n += build_mold_msg(&packet[n], s_msg, SYSTEM_EVENT_LEN);
    build_order_add(a_msg, bid);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    ask.order_ref_num = 200;
    ask.price = 1230500;
    build_order_add(a_msg, ask);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 0, 3);
    push_packet(dut, packet, n);
    check(dut->fire_count, 0, "no H yet, so nothing fires (fail closed)");
    check(read_status(dut, REG_SYMBOL_STATE), (1 << 12) | (1 << 10), "no state, not trading, book ok");

    // 2) seq 3: H 'T', then another ask at the trigger
    n = MOLD_HEADER_LEN;
    act.trading_state = 'T';
    build_trading_action(h_msg, act);
    n += build_mold_msg(&packet[n], h_msg, TRADING_ACTION_LEN);
    ask.order_ref_num = 201;
    ask.price = 1230500;
    build_order_add(a_msg, ask);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 3, 2);
    push_packet(dut, packet, n);
    check(dut->fire_count, 1, "trading now, fires");
    check(axi_read(dut, REG_CONTROL), 0xA, "and the fire disarmed us");
    axi_write(dut, REG_CONTROL, 0x8); // clear the fire and re-arm, so only the halts decide the rest
    axi_write(dut, REG_CONTROL, 0x1);

    // 3) seq 5: H 'H' (news pending), then an even better ask
    n = MOLD_HEADER_LEN;
    act.trading_state = 'H';
    act.reason = "T1";
    build_trading_action(h_msg, act);
    n += build_mold_msg(&packet[n], h_msg, TRADING_ACTION_LEN);
    ask.order_ref_num = 202;
    ask.price = 1230400;
    build_order_add(a_msg, ask);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 5, 2);
    push_packet(dut, packet, n);
    check(dut->fire_count, 1, "halted, no fire");
    check(read_status(dut, REG_SYMBOL_STATE), (1 << 12) | (1 << 10) | 'H', "state 'H', not trading");

    // 4) seq 7: H 'T' back, but Nasdaq operationally halts it
    n = MOLD_HEADER_LEN;
    act.trading_state = 'T';
    act.reason = "";
    build_trading_action(h_msg, act);
    n += build_mold_msg(&packet[n], h_msg, TRADING_ACTION_LEN);
    oph.market_code = 'Q';
    oph.action = 'H';
    build_operational_halt(oph_msg, oph);
    n += build_mold_msg(&packet[n], oph_msg, OPERATIONAL_HALT_LEN);
    ask.order_ref_num = 203;
    ask.price = 1230300;
    build_order_add(a_msg, ask);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 7, 3);
    push_packet(dut, packet, n);
    check(dut->fire_count, 1, "Nasdaq op halt, no fire");
    check(read_status(dut, REG_SYMBOL_STATE), (1 << 12) | (1 << 10) | (1 << 8) | 'T', "state 'T' + op halt bit, not trading");

    // 5) seq 10: Nasdaq lifts it, BX halts it (doesn't matter to us), another ask
    n = MOLD_HEADER_LEN;
    oph.market_code = 'Q';
    oph.action = 'T';
    build_operational_halt(oph_msg, oph);
    n += build_mold_msg(&packet[n], oph_msg, OPERATIONAL_HALT_LEN);
    oph.market_code = 'B';
    oph.action = 'H';
    build_operational_halt(oph_msg, oph);
    n += build_mold_msg(&packet[n], oph_msg, OPERATIONAL_HALT_LEN);
    ask.order_ref_num = 204;
    ask.price = 1230200;
    build_order_add(a_msg, ask);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 10, 3);
    push_packet(dut, packet, n);
    check(dut->fire_count, 2, "trading again (BX halt doesn't count), fires");
    check(read_status(dut, REG_SYMBOL_STATE), (1 << 12) | (1 << 10) | (1 << 9) | 'T', "state 'T', trading");

    check(dut->packet_count, 5, "5 packets");
    check(dut->gap_count, 0, "no gaps");
    check(dut->miss_count, 0, "no misses");

    dut->final();
    delete dut;
}

// a gap = lost packets that could've had anything for our symbol, so it trips the kill switch
// nothing fires until software re-arms, even with an ask right at our trigger
static void test_gap_trips_kill_switch(){
    std::printf("TEST8: a sequence gap trips the kill switch end to end until software re-arms\n");
    Vtop *dut = fresh_dut();

    preload(dut, true, true, 1230500, 100, 1000, 50); // buy 100 if the ask is 123.05 or better

    TradingAction act;
    act.stock_locate = 1;
    act.tracking_num = 1;
    act.timestamp = 500;
    act.stock = "AAPL";
    act.trading_state = 'T';
    act.reason = "";

    OrderAdd bid;
    bid.stock_locate = 1;
    bid.tracking_num = 2;
    bid.timestamp = 1000;
    bid.order_ref_num = 100;
    bid.is_buy = true;
    bid.shares = 500;
    bid.stock = "AAPL";
    bid.price = 1230000;

    OrderAdd ask = bid;
    ask.is_buy = false;
    ask.shares = 300;

    uint8_t h_msg[TRADING_ACTION_LEN];
    uint8_t a_msg[ORDER_ADD_LEN];
    uint8_t packet[128]; // 20B header + (2+12)B S + (2+25)B H + (2+36)B A = 99B
    size_t n;

    // seq 1: H 'T' + a bid, so next expected is 3
    n = MOLD_HEADER_LEN;
    uint8_t s_msg[SYSTEM_EVENT_LEN];
    build_system_event(s_msg, 'S', 400);
    n += build_mold_msg(&packet[n], s_msg, SYSTEM_EVENT_LEN);
    build_trading_action(h_msg, act);
    n += build_mold_msg(&packet[n], h_msg, TRADING_ACTION_LEN);
    build_order_add(a_msg, bid);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 0, 3);
    push_packet(dut, packet, n);

    // seq 5: 3 and 4 never showed up, and this ask would fire on its own
    n = MOLD_HEADER_LEN;
    ask.order_ref_num = 200;
    ask.price = 1230500;
    build_order_add(a_msg, ask);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 5, 1);
    push_packet(dut, packet, n);
    check(dut->gap_count, 2, "2 msgs lost");
    check(dut->fire_count, 0, "gap disarmed us before the ask got there");
    check(axi_read(dut, REG_CONTROL), 0x6, "disarmed, [2] says a gap did it");

    // software decides the book is fine, clears the gap and re-arms
    axi_write(dut, REG_CONTROL, 0x4);
    axi_write(dut, REG_CONTROL, 0x1);
    check(axi_read(dut, REG_CONTROL), 0x3, "re-armed, gap bit cleared");

    // seq 6: a better ask fires now
    n = MOLD_HEADER_LEN;
    ask.order_ref_num = 201;
    ask.price = 1230400;
    build_order_add(a_msg, ask);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 6, 1);
    push_packet(dut, packet, n);
    check(dut->fire_count, 1, "fires again after the re-arm");

    dut->final();
    delete dut;
}

// once the book has lost an order its top can be wrong in either direction, so nothing fires until a reset,
// even on an update that looks perfectly good
static void test_book_not_ok_never_fires(){
    std::printf("TEST9: after a level collision or a miss, nothing fires (even on a good looking ask)\n");

    OrderAdd bid;
    bid.stock_locate = 1;
    bid.tracking_num = 1;
    bid.timestamp = 1000;
    bid.order_ref_num = 100;
    bid.is_buy = true;
    bid.shares = 500;
    bid.stock = "AAPL";
    bid.price = 1230000;

    OrderAdd ask = bid;
    ask.is_buy = false;
    ask.shares = 300;

    OrderDelete del;
    del.stock_locate = 1;
    del.tracking_num = 3;
    del.timestamp = 3000;

    uint8_t a_msg[ORDER_ADD_LEN];
    uint8_t d_msg[ORDER_DELETE_LEN];
    uint8_t packet[256];
    size_t n;

    // 1) collision: ask 123.05 is $10.24 under 133.29, so it lands in a ladder slot that already has a price
    Vtop *dut = fresh_dut();
    preload(dut, true, true, 1230500, 100, 1000, 50); // buy 100 if the ask is 123.05 or better
    push_trading_state(dut, 1, 'T');

    n = MOLD_HEADER_LEN;
    build_order_add(a_msg, bid);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    ask.order_ref_num = 200;
    ask.price = 1332900;
    build_order_add(a_msg, ask);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 2, 2);
    push_packet(dut, packet, n);
    check(dut->fire_count, 0, "spread too wide");

    n = MOLD_HEADER_LEN;
    ask.order_ref_num = 201;
    ask.price = 1230500;
    build_order_add(a_msg, ask);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 4, 1);
    push_packet(dut, packet, n);
    check(dut->level_collision_count, 1, "collided");
    check(dut->fire_count, 0, "the collided ask never fires");

    // a different slot, a real ask at 123.04: would fire on its own
    n = MOLD_HEADER_LEN;
    ask.order_ref_num = 202;
    ask.price = 1230400;
    build_order_add(a_msg, ask);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 5, 1);
    push_packet(dut, packet, n);
    check(read_status(dut, REG_BEST_ASK_PRICE), 1230400, "the book does show the 123.04 ask");
    check(dut->fire_count, 0, "but a book that lost a level doesn't fire");
    check(read_status(dut, REG_SYMBOL_STATE), (1 << 12) | (1 << 9) | 'T', "trading, but [10] says the book isn't ok");
    dut->final();
    delete dut;

    // 2) miss: a delete for an order we never saw means we lost its add somewhere
    dut = fresh_dut();
    preload(dut, true, true, 1230500, 100, 1000, 50);
    push_trading_state(dut, 1, 'T');

    n = MOLD_HEADER_LEN;
    build_order_add(a_msg, bid);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    del.order_ref_num = 999;
    build_order_delete(d_msg, del);
    n += build_mold_msg(&packet[n], d_msg, ORDER_DELETE_LEN);
    build_mold_header(&packet[0], 2, 2);
    push_packet(dut, packet, n);
    check(dut->miss_count, 1, "missed");

    n = MOLD_HEADER_LEN;
    ask.order_ref_num = 203;
    ask.price = 1230500;
    build_order_add(a_msg, ask);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 4, 1);
    push_packet(dut, packet, n);
    check(dut->fire_count, 0, "ask at our trigger, but the book is missing an order");
    dut->final();
    delete dut;
}

// level-triggered without this: every book update while the ask sits at our trigger sent the same order again
static void test_one_shot_end2end(){
    std::printf("TEST10: a fire disarms end to end, so the same ask doesn't fire again until software re-arms\n");
    Vtop *dut = fresh_dut();

    preload(dut, true, true, 1230500, 100, 1000, 50); // buy 100 if the ask is 123.05 or better
    push_trading_state(dut, 1, 'T');

    OrderAdd bid;
    bid.stock_locate = 1;
    bid.tracking_num = 1;
    bid.timestamp = 1000;
    bid.order_ref_num = 100;
    bid.is_buy = true;
    bid.shares = 500;
    bid.stock = "AAPL";
    bid.price = 1230000;

    OrderAdd ask = bid;
    ask.is_buy = false;
    ask.shares = 300;
    ask.order_ref_num = 200;
    ask.price = 1230500;

    uint8_t a_msg[ORDER_ADD_LEN];
    uint8_t packet[256];
    size_t n;

    // seq 2: bid + ask at the trigger, fires
    n = MOLD_HEADER_LEN;
    build_order_add(a_msg, bid);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_order_add(a_msg, ask);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 2, 2);
    push_packet(dut, packet, n);
    check(dut->fire_count, 1, "fires once");
    check(axi_read(dut, REG_CONTROL), 0xA, "disarmed, [3] says a fire did it");

    // seq 4, 5: 2 unrelated bids, the ask is still at our trigger
    for (uint64_t seq = 4; seq <= 5; seq++){
        n = MOLD_HEADER_LEN;
        bid.order_ref_num = 100 + seq;
        bid.price = 1229000 - 100*(uint32_t)seq; // whole pennies, like every real price from $1 up
        build_order_add(a_msg, bid);
        n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
        build_mold_header(&packet[0], seq, 1);
        push_packet(dut, packet, n);
    }
    check(dut->fire_count, 1, "no re-send on updates that didn't change anything we went after");
    check(dut->level_collision_count, 0, "(no collisions, so this isn't book_ok blocking it)");

    // software clears it and re-arms, the next update fires again
    axi_write(dut, REG_CONTROL, 0x8);
    axi_write(dut, REG_CONTROL, 0x1);
    n = MOLD_HEADER_LEN;
    bid.order_ref_num = 110;
    bid.price = 1228000;
    build_order_add(a_msg, bid);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 6, 1);
    push_packet(dut, packet, n);
    check(dut->fire_count, 2, "fires again after the re-arm");

    dut->final();
    delete dut;
}

// the race: armed to sell into a 123.00 bid, and someone else's execution takes that whole level first
// the book used to publish once with the old top before WALK found the new one, and that's enough to fire
static void test_no_fire_on_emptied_top(){
    std::printf("TEST11: no fire on a top level that just emptied (the book publishes the new top, not the old one)\n");
    Vtop *dut = fresh_dut();

    preload(dut, false, false, 1230000, 100, 1000, 50); // sell 100 if the bid is 123.00 or better, not armed yet
    push_trading_state(dut, 1, 'T');

    OrderAdd bid;
    bid.stock_locate = 1;
    bid.tracking_num = 1;
    bid.timestamp = 1000;
    bid.order_ref_num = 100;
    bid.is_buy = true;
    bid.shares = 500;
    bid.stock = "AAPL";
    bid.price = 1230000;

    OrderAdd ask = bid;
    ask.is_buy = false;
    ask.order_ref_num = 200;
    ask.shares = 300;
    ask.price = 1230500;

    OrderExecuted exc;
    exc.stock_locate = 1;
    exc.tracking_num = 2;
    exc.timestamp = 2000;
    exc.order_ref_num = 100;
    exc.shares = 500;
    exc.match_num = 1;

    uint8_t a_msg[ORDER_ADD_LEN];
    uint8_t e_msg[ORDER_EXECUTED_LEN];
    uint8_t packet[256];
    size_t n;

    // seq 2: bids at 123.00 and 122.95, an ask at 123.05
    n = MOLD_HEADER_LEN;
    build_order_add(a_msg, bid);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    bid.order_ref_num = 101;
    bid.shares = 400;
    bid.price = 1229500;
    build_order_add(a_msg, bid);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_order_add(a_msg, ask);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 2, 3);
    push_packet(dut, packet, n);
    check(dut->fire_count, 0, "not armed");

    axi_write(dut, REG_CONTROL, 0x1); // armed, sell

    // seq 5: the whole 123.00 bid gets executed
    n = MOLD_HEADER_LEN;
    build_order_executed(e_msg, exc);
    n += build_mold_msg(&packet[n], e_msg, ORDER_EXECUTED_LEN);
    build_mold_header(&packet[0], 5, 1);
    push_packet(dut, packet, n);
    check(read_status(dut, REG_BEST_BID_PRICE), 1229500, "best bid is 122.95 now");
    check(dut->fire_count, 0, "no fire into the bid that's already gone");

    dut->final();
    delete dut;
}

// A/B feeds: every packet shows up twice on purpose, the 2nd copy must not touch the book
static void test_ab_duplicate_end2end(){
    std::printf("TEST12: a repeated packet (A/B feed) doesn't change the book twice\n");
    Vtop *dut = fresh_dut();

    preload(dut, false, true, 1230500, 100, 1000, 50);
    push_trading_state(dut, 1, 'T');

    OrderAdd bid;
    bid.stock_locate = 1;
    bid.tracking_num = 1;
    bid.timestamp = 1000;
    bid.order_ref_num = 100;
    bid.is_buy = true;
    bid.shares = 500;
    bid.stock = "AAPL";
    bid.price = 1230000;

    uint8_t a_msg[ORDER_ADD_LEN];
    uint8_t packet[128];
    size_t n = MOLD_HEADER_LEN;
    build_order_add(a_msg, bid);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 2, 1);
    push_packet(dut, packet, n); // A side
    push_packet(dut, packet, n); // B side, same packet

    check(read_status(dut, REG_BEST_BID_SHARES), 500, "500 at the bid, not 1000");
    check(read_status(dut, REG_DUP_COUNT), 1, "1 repeat dropped");
    check(dut->gap_count, 0, "not a gap");
    check((read_status(dut, REG_SYMBOL_STATE) >> 10) & 1, 1, "book still ok");

    dut->final();
    delete dut;
}

// a packet that ends mid msg loses its later msgs, and the next packet's seq won't show it
static void test_truncated_packet_disarms(){
    std::printf("TEST13: a packet cut off mid msg disarms, so nothing fires on what came after\n");
    Vtop *dut = fresh_dut();

    preload(dut, true, true, 1230500, 100, 1000, 50); // buy 100 if the ask is 123.05 or better
    push_trading_state(dut, 1, 'T');

    OrderAdd bid;
    bid.stock_locate = 1;
    bid.tracking_num = 1;
    bid.timestamp = 1000;
    bid.order_ref_num = 100;
    bid.is_buy = true;
    bid.shares = 500;
    bid.stock = "AAPL";
    bid.price = 1230000;
    OrderAdd ask = bid;
    ask.is_buy = false;
    ask.order_ref_num = 200;
    ask.shares = 300;
    ask.price = 1240000;

    uint8_t a_msg[ORDER_ADD_LEN];
    uint8_t packet[256];
    size_t n = MOLD_HEADER_LEN;
    build_order_add(a_msg, bid);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_order_add(a_msg, ask);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 2, 2);
    push_packet(dut, packet, n - 10); // the 2nd add loses its last 10 bytes
    check(axi_read(dut, REG_CONTROL), 0x12, "disarmed, [4] says broken framing did it");
    check(read_status(dut, REG_MSG_ERROR_COUNT), 1, "the cut add was dropped, not parsed");

    // seq 4: an ask at the trigger would fire if we were still armed
    n = MOLD_HEADER_LEN;
    ask.order_ref_num = 201;
    ask.price = 1230500;
    build_order_add(a_msg, ask);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 4, 1);
    push_packet(dut, packet, n);
    check(dut->fire_count, 0, "no fire after the broken packet");
    check(read_status(dut, REG_BEST_ASK_PRICE), 1230500, "the next packet still parsed fine");
    dut->final();
    delete dut;

    // the packet frames fine, but 1 msg's MoldUDP length doesn't match its ITCH type (only the parser can see that)
    dut = fresh_dut();
    preload(dut, true, true, 1230500, 100, 1000, 50);
    push_trading_state(dut, 1, 'T');
    n = MOLD_HEADER_LEN;
    build_order_add(a_msg, bid);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN - 4); // says 32B, an A is 36
    build_mold_header(&packet[0], 2, 1);
    push_packet(dut, packet, n);
    check(axi_read(dut, REG_CONTROL), 0x12, "a bad msg disarms too");
    check(read_status(dut, REG_MSG_ERROR_COUNT), 1, "the parser dropped it");
    check(read_status(dut, REG_BEST_BID_PRICE), 0, "and it never reached the book");
    dut->final();
    delete dut;
}

// a packet with just an ask at our trigger (seq 2), optionally followed by more bytes in the same packet
static size_t trigger_packet(uint8_t *packet, bool trailing_msg){
    OrderAdd bid;
    bid.stock_locate = 1;
    bid.tracking_num = 1;
    bid.timestamp = 1000;
    bid.order_ref_num = 100;
    bid.is_buy = true;
    bid.shares = 500;
    bid.stock = "AAPL";
    bid.price = 1230000;
    OrderAdd ask = bid;
    ask.is_buy = false;
    ask.order_ref_num = 200;
    ask.shares = 300;
    ask.price = 1230500;

    uint8_t a_msg[ORDER_ADD_LEN];
    size_t n = MOLD_HEADER_LEN;
    build_order_add(a_msg, bid);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    build_order_add(a_msg, ask);
    n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
    if (trailing_msg){
        n += add_skip_msg(&packet[n], 'I'); // a 50B NOII the book never sees, arriving while the fire is being decided
    }
    build_mold_header(&packet[0], 2, trailing_msg ? 3 : 2);
    return n;
}

// fire latency is from the last byte of the msg that fired, so bytes arriving after it can't change it
// packet latency is from the first byte of that msg's packet, so the next packet starting can't change it
static void test_latency_from_the_msg_that_fired(){
    std::printf("TEST14: latency is measured from the msg that fired, not whatever byte came in last\n");
    uint8_t packet[256];

    // baseline: the trigger packet alone
    Vtop *dut = fresh_dut();
    preload(dut, true, true, 1230500, 100, 1000, 50);
    push_trading_state(dut, 1, 'T');
    size_t n = trigger_packet(packet, false);
    push_packet(dut, packet, n);
    check(dut->fire_count, 1, "baseline fires");
    uint32_t fire_base = read_status(dut, REG_FIRE_LATENCY);
    uint32_t pkt_base = read_status(dut, REG_PACKET_LATENCY);
    check(fire_base, 8, "8 cycles from the trigger msg's last byte to the fire (a change here is a latency change)");
    // the packet's first byte came 95 bytes before the trigger's last one, and the DMA side moves 1 byte per its cycle at best
    uint32_t min_spread = (uint32_t)((n - 1) * DMA_PERIOD / CORE_PERIOD);
    check(pkt_base >= fire_base + min_spread, 1, "packet latency counts from the packet's first byte");
    dut->final();
    delete dut;

    // same packet, plus a 50B msg after the trigger
    dut = fresh_dut();
    preload(dut, true, true, 1230500, 100, 1000, 50);
    push_trading_state(dut, 1, 'T');
    n = trigger_packet(packet, true);
    push_packet(dut, packet, n);
    check(dut->fire_count, 1, "fires");
    check(read_status(dut, REG_FIRE_LATENCY), fire_base, "bytes after the trigger msg don't change the fire latency");
    dut->final();
    delete dut;

    // the trigger packet, with the next packet right behind it
    dut = fresh_dut();
    preload(dut, true, true, 1230500, 100, 1000, 50);
    push_trading_state(dut, 1, 'T');
    n = trigger_packet(packet, false);
    push_packet(dut, packet, n, 0); // no drain, the next packet starts right away
    uint8_t hb[MOLD_HEADER_LEN];
    build_mold_header(&hb[0], 4, 0); // heartbeat
    push_packet(dut, hb, MOLD_HEADER_LEN);
    check(dut->fire_count, 1, "fires");
    check(read_status(dut, REG_FIRE_LATENCY), fire_base, "fire latency same as alone");
    check(read_status(dut, REG_PACKET_LATENCY), pkt_base, "the next packet starting doesn't change the packet latency");
    dut->final();
    delete dut;
}

// the trigger waits behind a long WALK (the top bid emptied, next bid 500 ticks down) while the parser fills up,
// so the book takes the msg behind the trigger the same cycle it publishes the trigger's top
static uint32_t fire_latency_behind_a_walk(bool queued_msg){
    Vtop *dut = fresh_dut();
    preload(dut, true, true, 1230500, 100, 100000, 50);
    push_trading_state(dut, 1, 'T');

    OrderAdd bid;
    bid.stock_locate = 1;
    bid.tracking_num = 1;
    bid.timestamp = 1000;
    bid.order_ref_num = 100;
    bid.is_buy = true;
    bid.shares = 500;
    bid.stock = "AAPL";
    bid.price = 1230000;
    OrderAdd far_bid = bid;
    far_bid.order_ref_num = 101;
    far_bid.price = 1180000; // 500 ticks under
    OrderAdd ask = bid;
    ask.is_buy = false;
    ask.order_ref_num = 200;
    ask.shares = 300;
    ask.price = 1230500;
    OrderAdd behind = bid;
    behind.order_ref_num = 300;
    behind.price = 1179900;
    OrderDelete del;
    del.stock_locate = 1;
    del.tracking_num = 1;
    del.timestamp = 1100;
    del.order_ref_num = 100;

    uint8_t packet[256];
    uint8_t msg[ORDER_ADD_LEN];
    size_t n = MOLD_HEADER_LEN;
    build_order_add(msg, bid);
    n += build_mold_msg(&packet[n], msg, ORDER_ADD_LEN);
    build_order_add(msg, far_bid);
    n += build_mold_msg(&packet[n], msg, ORDER_ADD_LEN);
    build_mold_header(&packet[0], 2, 2);
    push_packet(dut, packet, n);

    n = MOLD_HEADER_LEN;
    build_order_delete(msg, del);
    n += build_mold_msg(&packet[n], msg, ORDER_DELETE_LEN);
    build_order_add(msg, ask);
    n += build_mold_msg(&packet[n], msg, ORDER_ADD_LEN);
    if (queued_msg){
        build_order_add(msg, behind);
        n += build_mold_msg(&packet[n], msg, ORDER_ADD_LEN);
    }
    build_mold_header(&packet[0], 4, queued_msg ? 3 : 2);
    push_packet(dut, packet, n, CORE_PERIOD*1500);

    check(dut->fire_count, 1, "fires after the walk");
    uint32_t latency = read_status(dut, REG_FIRE_LATENCY);
    dut->final();
    delete dut;
    return latency;
}

static void test_latency_with_a_msg_queued_behind(){
    std::printf("TEST15: a msg queued right behind the trigger doesn't change its latency\n");
    uint32_t alone = fire_latency_behind_a_walk(false);
    uint32_t queued = fire_latency_behind_a_walk(true);
    check(queued, alone, "same latency with the next msg already waiting");
    check(alone > 100, 1, "and it includes the time spent waiting on the walk");
}

// the pipeline comes up (or switches symbols) in the middle of the day, and a halt lifting sends an H 'T'
// the book looks fine but it's missing every order from before, so it can't trade
static void test_mid_day_start_never_fires(){
    std::printf("TEST16: a book that missed the open never fires, and switching symbols disarms\n");
    uint8_t packet[256];

    Vtop *dut = fresh_dut();
    preload(dut, true, true, 1230500, 100, 1000, 50);
    push_trading_state(dut, 1, 'T', false); // no S 'S'
    size_t n = trigger_packet(packet, false);
    push_packet(dut, packet, n);
    check(read_status(dut, REG_BEST_ASK_PRICE), 1230500, "the ask is at our trigger");
    check(dut->fire_count, 0, "but the book started mid-day");
    check(read_status(dut, REG_SYMBOL_STATE), (1 << 9) | 'T', "trading, book not ok [10], didn't see the open [12]");
    dut->final();
    delete dut;

    // armed for locate 2, then software goes to locate 1: the trigger price was picked for the old symbol
    dut = fresh_dut();
    preload(dut, true, true, 1230500, 100, 1000, 50);
    axi_write(dut, REG_STOCK_LOCATE, 2);
    axi_write(dut, REG_COMMIT, 1);
    wait_book_ready(dut);
    axi_write(dut, REG_CONTROL, 0x1);
    axi_write(dut, REG_STOCK_LOCATE, 1);
    axi_write(dut, REG_COMMIT, 1);
    wait_book_ready(dut);
    check(axi_read(dut, REG_CONTROL) & 1, 0, "the switch disarmed it");
    push_trading_state(dut, 1, 'T');
    n = trigger_packet(packet, false);
    push_packet(dut, packet, n);
    check(dut->fire_count, 0, "the old symbol's trigger doesn't fire on the new one");
    dut->final();
    delete dut;
}

// the headline 8 cycles is for an add. an execute, cancel or delete reads the price level first, and a replace runs both halves
// here the book is set up while disarmed, then 1 more msg away from the top publishes and fires
static uint32_t latency_of(char type){
    Vtop *dut = fresh_dut();
    preload(dut, false, true, 1230500, 100, 1000, 50);
    push_trading_state(dut, 1, 'T');
    uint8_t packet[256];
    size_t n = trigger_packet(packet, false); // seq 2-3: bid 100 at 123.00, ask 200 at 123.05
    push_packet(dut, packet, n);
    check(dut->fire_count, 0, "disarmed while the book gets set up");
    axi_write(dut, REG_CONTROL, 0x1);

    n = MOLD_HEADER_LEN;
    if (type == 'E'){
        OrderExecuted e;
        e.stock_locate = 1;
        e.tracking_num = 2;
        e.timestamp = 2000;
        e.order_ref_num = 100;
        e.shares = 100; // 100 of the bid's 500
        e.match_num = 1;
        uint8_t m[ORDER_EXECUTED_LEN];
        build_order_executed(m, e);
        n += build_mold_msg(&packet[n], m, ORDER_EXECUTED_LEN);
    }
    else {
        OrderReplace u;
        u.stock_locate = 1;
        u.tracking_num = 2;
        u.timestamp = 2000;
        u.orig_order_ref_num = 100;
        u.new_order_ref_num = 101;
        u.shares = 400;
        u.price = 1230000; // same price, so the only bid level empties and comes back
        uint8_t m[ORDER_REPLACE_LEN];
        build_order_replace(m, u);
        n += build_mold_msg(&packet[n], m, ORDER_REPLACE_LEN);
    }
    build_mold_header(&packet[0], 4, 1);
    push_packet(dut, packet, n);
    check(dut->fire_count, 1, "fires");
    uint32_t latency = read_status(dut, REG_FIRE_LATENCY);
    dut->final();
    delete dut;
    return latency;
}

static void test_latency_per_type(){
    std::printf("TEST17: decision latency for a msg that isn't an add\n");
    uint32_t e = latency_of('E');
    uint32_t u = latency_of('U');
    std::printf("execute: %u cycles, replace: %u cycles\n", e, u);
    check(e, 9, "execute / cancel / delete: 9 cycles");
    check(u, 12, "replace: 12 cycles");
}

// software changes the size of an armed order and the price hits before it's done with the rest
// it should still be the whole old order, not the old price with the new size
static void test_half_written_config_never_fires(){
    std::printf("TEST18: a config change that's only half written never reaches an order\n");
    Vtop *dut = fresh_dut();
    preload(dut, true, true, 1230500, 100, 1000, 50); // armed: buy 100 at 123.05 or better
    push_trading_state(dut, 1, 'T');

    axi_write(dut, REG_ORDER_SHARES, 500); // on the way to 500 at 122.00, the price hasn't been written yet

    uint8_t packet[256];
    size_t n = trigger_packet(packet, false); // ask at 123.05
    push_packet(dut, packet, n);
    check(dut->fire_count, 1, "the old order still fires");
    check(dut->order_price, 1230500, "at the old price");
    check(dut->order_shares, 100, "with the old size");

    dut->final();
    delete dut;
}

// software looks, msgs get lost, then it arms. it has to find out instead of trading on a book with holes
static void test_gap_right_before_arming(){
    std::printf("TEST19: a gap that lands between software's last look and its arm write blocks the arm\n");
    Vtop *dut = fresh_dut();
    preload(dut, false, true, 1230500, 100, 1000, 50);
    push_trading_state(dut, 1, 'T'); // seq 0-1
    check(axi_read(dut, REG_CONTROL), 0x2, "software looks, nothing tripped");

    uint8_t packet[256];
    size_t n = trigger_packet(packet, false);
    build_mold_header(&packet[0], 10, 2); // seq 2-9 never showed up
    push_packet(dut, packet, n);
    check(dut->gap_count, 8, "8 msgs lost");

    axi_write(dut, REG_CONTROL, 0x1);
    check(axi_read(dut, REG_CONTROL), 0x6, "didn't arm, and [2] still says why");
    OrderAdd bid;
    bid.stock_locate = 1;
    bid.tracking_num = 1;
    bid.timestamp = 1000;
    bid.order_ref_num = 300;
    bid.is_buy = true;
    bid.shares = 500;
    bid.stock = "AAPL";
    bid.price = 1229000;
    uint8_t a_msg[ORDER_ADD_LEN];
    for (uint64_t seq = 12; seq <= 13; seq++){ // the ask is still at our trigger, so any update would fire if it was armed
        if (seq == 13){
            axi_write(dut, REG_CONTROL, 0x4); // software knows now, and decides it's fine
            axi_write(dut, REG_CONTROL, 0x1);
        }
        bid.order_ref_num = 300 + seq;
        bid.price -= 100;
        build_order_add(a_msg, bid);
        n = MOLD_HEADER_LEN;
        n += build_mold_msg(&packet[n], a_msg, ORDER_ADD_LEN);
        build_mold_header(&packet[0], seq, 1);
        push_packet(dut, packet, n);
        check(dut->fire_count, seq == 13 ? 1 : 0, seq == 13 ? "fires once software cleared it" : "no fire");
    }

    dut->final();
    delete dut;
}

static OrderAdd simple_add(uint64_t ref, bool is_buy, uint32_t price, uint32_t shares){
    OrderAdd msg;
    msg.stock_locate = 1;
    msg.tracking_num = 1;
    msg.timestamp = 1000;
    msg.order_ref_num = ref;
    msg.is_buy = is_buy;
    msg.shares = shares;
    msg.stock = "AAPL";
    msg.price = price;
    return msg;
}

static size_t append_add(uint8_t *dest, const OrderAdd &msg){
    uint8_t itch[ORDER_ADD_LEN];
    build_order_add(itch, msg);
    return build_mold_msg(dest, itch, ORDER_ADD_LEN);
}

static size_t append_delete(uint8_t *dest, uint64_t ref){
    OrderDelete msg;
    msg.stock_locate = 1;
    msg.tracking_num = 1;
    msg.timestamp = 1000;
    msg.order_ref_num = ref;
    uint8_t itch[ORDER_DELETE_LEN];
    build_order_delete(itch, msg);
    return build_mold_msg(dest, itch, ORDER_DELETE_LEN);
}

// 1 packet with 1 add in it, from whichever session
static void push_add(Vtop *dut, char session, uint64_t sequence, const OrderAdd &msg){
    uint8_t packet[64]; // 20B header + (2+36)B A = 58B
    size_t n = MOLD_HEADER_LEN + append_add(&packet[MOLD_HEADER_LEN], msg);
    build_mold_header(&packet[0], sequence, 1);
    std::memset(&packet[0], session, 10);
    push_packet(dut, packet, n);
}

// a new session numbers its msgs from 1 again. they used to get dropped as repeats until the numbers caught up,
// and then it traded on a book missing all of them
static void test_new_session(){
    std::printf("TEST20: a new session never mixes into the old book\n");
    Vtop *dut = fresh_dut();
    preload(dut, true, true, 1230500, 100, 100000, 50);
    push_trading_state(dut, 1, 'T'); // seq 0-1
    push_add(dut, 'S', 2, simple_add(100, true, 1230000, 500));
    push_add(dut, 'S', 3, simple_add(200, false, 1240000, 500));

    for (uint64_t seq = 1; seq <= 4; seq++){ // 4 is the one we need next, and it's at our trigger
        push_add(dut, 'T', seq, simple_add(1000 + seq, false, seq == 4 ? 1230500 : 1239000, 500));
    }
    check(dut->fire_count, 0, "doesn't fire on the new session's msgs");
    check(axi_read(dut, REG_CONTROL), 0x22, "disarmed, [5] says another session did it");
    check(read_status(dut, REG_DUP_COUNT), 0, "they aren't repeats");
    check(dut->best_ask_price, 1240000, "the old book didn't change");

    // the old session still works, so 1 stray packet doesn't cost us the book
    push_add(dut, 'S', 4, simple_add(201, false, 1238000, 500));
    check(dut->gap_count, 0, "no gap");
    check(dut->best_ask_price, 1238000, "old session goes on");

    // software moves over: empty book, and nothing trades until the new session's own open and H
    axi_write(dut, REG_CONTROL, 0x20);
    axi_write(dut, REG_CONTROL, 0x1);
    axi_write(dut, REG_RESTART, 1);
    check(axi_read(dut, REG_CONTROL) & 1, 0, "a restart disarms");
    wait_book_ready(dut);
    check(dut->best_ask_price, ASK_EMPTY, "asks wiped");
    check(dut->best_bid_price, BID_EMPTY, "bids wiped");
    axi_write(dut, REG_CONTROL, 0x1);
    push_add(dut, 'T', 5, simple_add(2000, true, 1229000, 500));
    push_add(dut, 'T', 6, simple_add(2001, false, 1230500, 500));
    check(dut->fire_count, 0, "didn't see this session's open, no fire");
    check(axi_read(dut, REG_CONTROL), 0x3, "still armed, the new session is ours now");
    check(dut->gap_count, 0, "its first packet isn't a gap");
    check(dut->best_ask_price, 1230500, "its msgs go in the book");

    dut->final();
    delete dut;
}

// 600 shares traded on an order that had 100. the book had to be wrong before that msg showed up
static void test_impossible_execution(){
    std::printf("TEST21: an execution bigger than its order stops trading\n");
    Vtop *dut = fresh_dut();
    preload(dut, true, true, 1230500, 100, 100000, 50);
    push_trading_state(dut, 1, 'T');
    push_add(dut, 'S', 2, simple_add(100, true, 1230000, 500));
    push_add(dut, 'S', 3, simple_add(200, false, 1240000, 100));

    OrderExecuted exc;
    exc.stock_locate = 1;
    exc.tracking_num = 1;
    exc.timestamp = 1000;
    exc.order_ref_num = 200;
    exc.shares = 600;
    exc.match_num = 1;
    uint8_t itch[ORDER_EXECUTED_LEN];
    uint8_t packet[64];
    build_order_executed(itch, exc);
    size_t n = MOLD_HEADER_LEN + build_mold_msg(&packet[MOLD_HEADER_LEN], itch, ORDER_EXECUTED_LEN);
    build_mold_header(&packet[0], 4, 1);
    push_packet(dut, packet, n);
    check((read_status(dut, REG_SYMBOL_STATE) >> 10) & 1, 0, "book not ok");
    check(dut->miss_count, 1, "counted as a miss");

    push_add(dut, 'S', 5, simple_add(300, false, 1230500, 500));
    check(dut->fire_count, 0, "so an ask at our trigger doesn't fire");

    dut->final();
    delete dut;
}

// software reads 1 register at a time while the market keeps moving
static void test_snapshot(){
    std::printf("TEST22: status reads come from 1 moment\n");
    Vtop *dut = fresh_dut();
    preload(dut, false, true, 1230500, 100, 100000, 50);
    push_trading_state(dut, 1, 'T');
    push_add(dut, 'S', 2, simple_add(100, true, 1230000, 500));
    push_add(dut, 'S', 3, simple_add(200, false, 1230500, 300));

    axi_write(dut, REG_SNAPSHOT, 1);
    uint32_t bid = axi_read(dut, REG_BEST_BID_PRICE);

    // both sides fall 10 cents between 2 reads
    uint8_t packet[256]; // 20B header + 2*(2+19)B D + 2*(2+36)B A = 138B
    size_t n = MOLD_HEADER_LEN;
    n += append_delete(&packet[n], 100);
    n += append_add(&packet[n], simple_add(101, true, 1229000, 500));
    n += append_delete(&packet[n], 200);
    n += append_add(&packet[n], simple_add(201, false, 1229500, 400));
    build_mold_header(&packet[0], 4, 4);
    push_packet(dut, packet, n);
    check(dut->best_ask_price, 1229500, "the market really moved");

    check(bid, 1230000, "bid from the snapshot");
    check(axi_read(dut, REG_BEST_ASK_PRICE), 1230500, "ask from the same moment, not under the bid");
    check(axi_read(dut, REG_BEST_ASK_SHARES), 300, "shares too");
    check(axi_read(dut, REG_PACKET_COUNT), 3, "and the counters");
    axi_write(dut, REG_SNAPSHOT, 1);
    check(axi_read(dut, REG_BEST_BID_PRICE), 1229000, "a new snapshot has the new bid");
    check(axi_read(dut, REG_BEST_ASK_PRICE), 1229500, "and the new ask");
    check(axi_read(dut, REG_BEST_ASK_SHARES), 400, "and its shares");

    dut->final();
    delete dut;
}

// the restart lands while an old packet is still coming in, and pieces of it are in every stage
static void test_restart_mid_packet(){
    std::printf("TEST23: a restart partway through a packet, nothing old gets in the new book\n");
    uint8_t old_packet[256];
    size_t old_len = MOLD_HEADER_LEN;
    for (uint64_t k = 0; k < 3; k++){
        old_len += append_add(&old_packet[old_len], simple_add(500 + k, true, 1230000 + 100*(uint32_t)k, 500));
    }
    build_mold_header(&old_packet[0], 2, 3);

    for (size_t at = 1; at < old_len; at++){
        Vtop *dut = fresh_dut();
        preload(dut, false, true, 1230500, 100, 100000, 50);
        push_trading_state(dut, 1, 'T');
        for (size_t i = 0; i < old_len; i++){
            if (i == at){
                axi_write(dut, REG_RESTART, 1);
            }
            push_byte(dut, old_packet[i], i == old_len - 1);
        }
        dut->s_axis_tvalid = 0;
        wait_book_ready(dut);

        // the new session, from its open
        uint8_t packet[128];
        uint8_t itch[SYSTEM_EVENT_LEN];
        build_system_event(itch, 'S', 400);
        size_t n = MOLD_HEADER_LEN + build_mold_msg(&packet[MOLD_HEADER_LEN], itch, SYSTEM_EVENT_LEN);
        n += append_add(&packet[n], simple_add(1, true, 1000000, 70));
        build_mold_header(&packet[0], 1, 2);
        std::memset(&packet[0], 'T', 10);
        push_packet(dut, packet, n);
        check(dut->best_bid_price, 1000000, "only the new session's bid");
        check(dut->best_bid_shares, 70, "and its shares");
        check((read_status(dut, REG_SYMBOL_STATE) >> 10) & 1, 1, "book ok");
        check(axi_read(dut, REG_CONTROL), 0x2, "no warnings");
        push_packet(dut, packet, 0 + n); // the same packet again
        check(read_status(dut, REG_DUP_COUNT), 1, "the new session's numbers are the ones that count");
        dut->final();
        delete dut;
    }
}

// a reset leaves the size at 0, so this is software forgetting to set it
static void test_no_size_never_fires(){
    std::printf("TEST24: armed with no order size, nothing goes out\n");
    Vtop *dut = fresh_dut();
    preload(dut, true, true, 1230500, 0, 1000, 50);
    push_trading_state(dut, 1, 'T');
    uint8_t packet[256];
    size_t n = trigger_packet(packet, false);
    push_packet(dut, packet, n);
    check(dut->fire_count, 0, "no order for 0 shares");
    check(axi_read(dut, REG_CONTROL), 0x3, "still armed");

    dut->final();
    delete dut;
}

// a price typo. trade_signal thinks it's a great deal, the risk gate doesn't
static void test_risk_gate_stops_a_typo(){
    std::printf("TEST25: a buy at 10x the market gets blocked\n");
    Vtop *dut = fresh_dut();
    preload(dut, false, true, 12305000, 100, 1000, 50);
    axi_write(dut, REG_PRICE_BAND, 10000); // $1.00
    axi_write(dut, REG_COMMIT, 1);
    axi_write(dut, REG_CONTROL, 0x1);
    push_trading_state(dut, 1, 'T');
    uint8_t packet[256];
    size_t n = trigger_packet(packet, false);
    push_packet(dut, packet, n);
    check(dut->fire_count, 0, "nothing went out");
    check(axi_read(dut, REG_CONTROL), 0x42, "disarmed, [6] says the risk gate did it");
    check(read_status(dut, REG_BLOCKED_COUNT), 1, "1 blocked");
    check(axi_read(dut, REG_BLOCK_REASON), 1 << 3, "because of the price");
    axi_write(dut, REG_CONTROL, 0x1);
    check(axi_read(dut, REG_CONTROL), 0x42, "can't arm over it");
    axi_write(dut, REG_CONTROL, 0x40);
    axi_write(dut, REG_CONTROL, 0x1);
    check(axi_read(dut, REG_CONTROL), 0x3, "can once it's cleared");

    dut->final();
    delete dut;
}

// 400 shares an order and a limit of 1000, so the 3rd one doesn't fit
static void test_risk_gate_position(){
    std::printf("TEST26: orders add up until software says what we really have\n");
    Vtop *dut = fresh_dut();
    preload(dut, false, true, 1230500, 400, 1000, 50);
    axi_write(dut, REG_MAX_POSITION, 1000);
    axi_write(dut, REG_COMMIT, 1);
    push_trading_state(dut, 1, 'T');
    push_add(dut, 'S', 2, simple_add(100, true, 1230000, 500));
    push_add(dut, 'S', 3, simple_add(200, false, 1230500, 500));
    uint64_t seq = 4;
    auto arm_and_update = [&](){
        axi_write(dut, REG_CONTROL, 0x8); // clear the last fire
        axi_write(dut, REG_CONTROL, 0x1);
        push_add(dut, 'S', seq, simple_add(300 + seq, true, 1229000, 100));
        seq++;
    };
    arm_and_update();
    arm_and_update();
    check(dut->fire_count, 2, "800 shares sent");
    check(read_status(dut, REG_SENT_BUYS), 800, "and counted");
    arm_and_update();
    check(dut->fire_count, 2, "the 3rd would make 1200");
    check(axi_read(dut, REG_CONTROL) & 0x41, 0x40, "blocked and disarmed");

    // only 100 of the 800 filled and the rest got cancelled
    axi_write(dut, REG_POSITION, 100);
    axi_write(dut, REG_COMMIT, 1);
    axi_write(dut, REG_CONTROL, 0x40);
    arm_and_update();
    check(dut->fire_count, 3, "room again");
    check(read_status(dut, REG_SENT_BUYS), 400, "counting from the new position");

    dut->final();
    delete dut;
}

int main(int argc, char **argv){
    Verilated::commandArgs(argc, argv);

    test_reset();
    test_end2end_book();
    test_end2end_fire();
    test_gap_detection();
    test_kill_switch();
    test_real_mix_packet();
    test_halts_end2end();
    test_gap_trips_kill_switch();
    test_book_not_ok_never_fires();
    test_one_shot_end2end();
    test_no_fire_on_emptied_top();
    test_ab_duplicate_end2end();
    test_truncated_packet_disarms();
    test_latency_from_the_msg_that_fired();
    test_latency_with_a_msg_queued_behind();
    test_mid_day_start_never_fires();
    test_latency_per_type();
    test_half_written_config_never_fires();
    test_gap_right_before_arming();
    test_new_session();
    test_impossible_execution();
    test_snapshot();
    test_restart_mid_packet();
    test_no_size_never_fires();
    test_risk_gate_stops_a_typo();
    test_risk_gate_position();

    std::printf("\n%s (Failures: %d)\n",
                failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}