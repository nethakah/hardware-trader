/*
rm -rf obj_dir
verilator --cc --exe --build -j 0 --assert +define+SIM --top-module top_csr rtl/top_csr.sv tb/tb_top_csr.cpp
./obj_dir/Vtop_csr
*/

#include "Vtop_csr.h"
#include <verilated.h>
#include <cstdio>
#include <cstdint>
#include <deque>
#include <random>
#include "contracts.hpp"

static int failures = 0;
static constexpr int RESET_CYCLES = 5;

// reg byte addresses
static constexpr uint32_t REG_CONTROL = 0x00;
static constexpr uint32_t REG_TRIGGER_PRICE = 0x04;
static constexpr uint32_t REG_ORDER_SHARES = 0x08;
static constexpr uint32_t REG_SPREAD_MAX = 0x0C;
static constexpr uint32_t REG_SIZE_MIN = 0x10;
static constexpr uint32_t REG_STOCK_LOCATE = 0x14;
static constexpr uint32_t REG_SIDE = 0x18;
static constexpr uint32_t REG_COMMIT = 0x1C;
static constexpr uint32_t REG_BEST_BID_PRICE = 0x20;
static constexpr uint32_t REG_BEST_BID_SHARES = 0x24;
static constexpr uint32_t REG_BEST_ASK_PRICE = 0x28;
static constexpr uint32_t REG_BEST_ASK_SHARES = 0x2C;
static constexpr uint32_t REG_SPREAD = 0x30;
static constexpr uint32_t REG_FIRE_COUNT = 0x34;
static constexpr uint32_t REG_PACKET_COUNT = 0x38;
static constexpr uint32_t REG_GAP_COUNT = 0x3C;
static constexpr uint32_t REG_MISS_COUNT = 0x40;
static constexpr uint32_t REG_OVERFLOW_COUNT = 0x44;
static constexpr uint32_t REG_LEVEL_COLLISION = 0x48;
static constexpr uint32_t REG_FIRE_LATENCY = 0x4C;
static constexpr uint32_t REG_LATENCY_MIN = 0x50;
static constexpr uint32_t REG_LATENCY_MAX = 0x54;
static constexpr uint32_t REG_PACKET_LATENCY = 0x58;
static constexpr uint32_t REG_SYMBOL_STATE = 0x5C;
static constexpr uint32_t REG_DUP_COUNT = 0x60;
static constexpr uint32_t REG_MSG_ERROR_COUNT = 0x64;
static constexpr uint32_t REG_RESTART = 0x68;
static constexpr uint32_t REG_SNAPSHOT = 0x6C;

static void tick(Vtop_csr *dut){
    REQUIRES(dut != nullptr);
    //
    dut->clk = 0;
    dut->eval();
    dut->clk = 1;
    dut->eval();
    //
    ENSURES(dut->clk == 1);
}

static void reset(Vtop_csr *dut){
    REQUIRES(dut != nullptr);
    //
    dut->rst_n = 0;
    dut->s_axi_wvalid = 0;
    dut->s_axi_awvalid = 0;
    dut->s_axi_bready = 0;
    dut->s_axi_arvalid = 0;
    dut->s_axi_rready = 0;
    dut->s_axi_wstrb = 0xF;
    dut->best_bid_price = 0;
    dut->best_ask_price = 0;
    dut->best_bid_shares = 0;
    dut->best_ask_shares = 0;
    dut->spread = 0;
    dut->fire_count = 0;
    dut->packet_count = 0;
    dut->miss_count = 0;
    dut->overflow_count = 0;
    dut->level_collision_count = 0;
    dut->gap_count = 0;
    dut->fire_latency_cycles = 0;
    dut->fire_latency_min = 0xFFFFFFFF;
    dut->fire_latency_max = 0;
    dut->packet_latency_cycles = 0;
    dut->trading_state = 0;
    dut->nasdaq_op_halted = 0;
    dut->symbol_trading = 0;
    dut->book_ok = 0;
    dut->gap_detected = 0;
    dut->order_fire = 0;
    dut->frame_error = 0;
    dut->session_error = 0;
    dut->dup_count = 0;
    dut->msg_error_count = 0;

    for (int i = 0; i < RESET_CYCLES; i++){
        tick(dut);
    }
    dut->rst_n = 1;
    tick(dut);

    //
    ENSURES(dut->rst_n == 1);
}

static Vtop_csr *fresh_dut(){
    Vtop_csr *dut = new Vtop_csr;
    reset(dut);

    ENSURES(dut != nullptr);
    return dut;
}

static void check(uint64_t actual, uint64_t expected, const char *name){
    REQUIRES(name != nullptr);
    //
    
    if (actual != expected){
        std::printf("FAIL %-30s got: 0x%llx, expected: 0x%llx\n",
                    name, (unsigned long long)actual, (unsigned long long)expected);
        failures++;
    }
}

static void axi_write(
    Vtop_csr *dut,
    uint32_t addr,
    uint32_t data,
    uint8_t strb = 0xF, // 1 bit per byte, 0 = leave that byte alone
    int max_wait = 100
){
    REQUIRES(dut != nullptr);
    REQUIRES(dut->rst_n == 1);
    //

    dut->s_axi_awvalid = 1;
    dut->s_axi_awaddr = addr & 0xFF;
    dut->s_axi_wdata = data;
    dut->s_axi_wstrb = strb;
    dut->s_axi_wvalid = 1;
    dut->s_axi_bready = 1;

    bool aw_done = false;
    bool w_done = false;
    bool b_done = false;

    for (int i = 0; i < max_wait; i++){
        dut->eval();
        if (!w_done && dut->s_axi_wready){
            w_done = true;
        }
        if (!aw_done && dut->s_axi_awready){
            aw_done = true;
        }
        if (dut->s_axi_bvalid){
            b_done = true;
        }
        tick(dut);

        if (w_done) dut->s_axi_wvalid = 0;
        if (aw_done) dut->s_axi_awvalid = 0;
        if (b_done) break;
    }
    dut->s_axi_wvalid = 0;
    dut->s_axi_awvalid = 0;
    tick(dut); // to let bvalid clear
    dut->s_axi_bready = 0;

    if (!b_done){
        std::printf("FAILED: tried to write to 0x%02x but never got a response\n", addr);
        failures++;
    }
}

static uint32_t axi_read(
    Vtop_csr *dut,
    uint32_t addr,
    int max_wait = 100
){
    REQUIRES(dut != nullptr);
    REQUIRES(dut->rst_n == 1);
    //

    dut->s_axi_arvalid = 1;
    dut->s_axi_araddr = addr & 0xFF;
    dut->s_axi_rready = 1;

    uint32_t sample = 0;
    bool ar_done = false;
    bool r_done = false;

    for (int i = 0; i < max_wait; i++){
        dut->eval();
        if (!ar_done && dut->s_axi_arready){
            ar_done = true;
        }
        if (dut->s_axi_rvalid){
            sample = dut->s_axi_rdata;
            r_done = true;
        }
        tick(dut);

        if (ar_done) dut->s_axi_arvalid = 0;
        if (r_done) break;
    }
    dut->s_axi_arvalid = 0;
    tick(dut);
    dut->s_axi_rready = 0;

    if (!r_done){
        std::printf("FAILED: tried to read from 0x%02x but it never returned data\n", addr);
        failures++;
    }
    return sample;
}

// status registers hold what they were at the last snapshot
static uint32_t read_status(Vtop_csr *dut, uint32_t addr){
    axi_write(dut, REG_SNAPSHOT, 1);
    return axi_read(dut, addr);
}

// cfg should reset to a safe state
static void test_reset_safe(){
    std::printf("TEST1: config should reset disarmed\n");
    Vtop_csr *dut = fresh_dut();

    check(dut->cfg_armed, 0, "cfg_armed low at reset");
    check(dut->cfg_side, 0, "cfg_side");
    check(dut->cfg_trigger_price, 0, "cfg_trigger_price");
    check(dut->cfg_order_shares, 0, "cfg_order_shares");
    check(dut->cfg_stock_locate, 0, "cfg_stock_locate");

    //
    dut->final();
    delete dut;
}

// writes wait in the shadow regs, and a commit moves all of them to their cfg_* port at once
static void test_write_drives_cfg(){
    std::printf("TEST2: settings only reach cfg_* on a commit, all together\n");
    Vtop_csr *dut = fresh_dut();

    axi_write(dut, REG_TRIGGER_PRICE, 1230500);
    axi_write(dut, REG_ORDER_SHARES, 100);
    axi_write(dut, REG_STOCK_LOCATE, 0x98761234);
    axi_write(dut, REG_SPREAD_MAX, 1000);
    axi_write(dut, REG_SIZE_MIN, 50);
    axi_write(dut, REG_SIDE, 1);
    axi_write(dut, REG_COMMIT, 0); // bit 0 is low, so not a commit
    check(dut->cfg_trigger_price, 0, "cfg_trigger_price waits");
    check(dut->cfg_order_shares, 0, "cfg_order_shares waits");
    check(dut->cfg_stock_locate, 0, "cfg_stock_locate waits");
    check(dut->cfg_spread_max, 0, "cfg_spread_max waits");
    check(dut->cfg_size_min, 0, "cfg_size_min waits");
    check(dut->cfg_side, 0, "cfg_side waits");
    axi_write(dut, REG_COMMIT, 1);
    check(dut->cfg_trigger_price, 1230500, "cfg_trigger_price");
    check(dut->cfg_order_shares, 100, "cfg_order_shares");
    check(dut->cfg_stock_locate, 0x1234, "cfg_stock_locate cut to 16b");
    check(dut->cfg_spread_max, 1000, "cfg_spread_max");
    check(dut->cfg_size_min, 50, "cfg_size_min");
    check(dut->cfg_side, 1, "cfg_side");

    //
    dut->final();
    delete dut;
}

// bit 0 of control arms right away, but the side is a setting so it needs a commit like the rest
static void test_ctrl_bits(){
    std::printf("TEST3: arming is instant, the side waits for a commit\n");
    Vtop_csr *dut = fresh_dut();

    axi_write(dut, REG_CONTROL, 0x3);
    check(dut->cfg_armed, 1, "armed");
    check(dut->cfg_side, 0, "control can't set the side");
    axi_write(dut, REG_SIDE, 1);
    check(dut->cfg_side, 0, "still sell");
    check(dut->cfg_armed, 1, "still armed");
    axi_write(dut, REG_COMMIT, 1);
    check(dut->cfg_side, 1, "buy");
    check(dut->cfg_armed, 0, "a commit disarms");
    axi_write(dut, REG_CONTROL, 0x1);
    check(dut->cfg_armed, 1, "armed");
    axi_write(dut, REG_CONTROL, 0x0);
    check(dut->cfg_armed, 0, "unarmed");

    //
    dut->final();
    delete dut;
}

static void test_readback(){
    std::printf("TEST4: cfg regs read back what's in use\n");
    Vtop_csr *dut = fresh_dut();

    axi_write(dut, REG_TRIGGER_PRICE, 1230500);
    axi_write(dut, REG_ORDER_SHARES, 100);
    axi_write(dut, REG_SIDE, 1);
    axi_write(dut, REG_SPREAD_MAX, 1000);
    axi_write(dut, REG_SIZE_MIN, 50);
    axi_write(dut, REG_STOCK_LOCATE, 7);
    // software checks these before arming, so they can't show a setting that isn't in use yet
    for (uint32_t reg : {REG_TRIGGER_PRICE, REG_ORDER_SHARES, REG_SPREAD_MAX, REG_SIZE_MIN, REG_STOCK_LOCATE, REG_SIDE}){
        check(axi_read(dut, reg), 0, "not in use until the commit");
    }
    axi_write(dut, REG_COMMIT, 1);
    check(axi_read(dut, REG_TRIGGER_PRICE), 1230500, "read back trigger_price");
    check(axi_read(dut, REG_ORDER_SHARES), 100, "read back of order_shares");
    check(axi_read(dut, REG_SPREAD_MAX), 1000, "read back spread_max");
    check(axi_read(dut, REG_SIZE_MIN), 50, "read back size_min");
    check(axi_read(dut, REG_STOCK_LOCATE), 7, "read back stock_locate");
    check(axi_read(dut, REG_SIDE), 1, "read back side");
    axi_write(dut, REG_CONTROL, 0x1);
    check(axi_read(dut, REG_CONTROL), 0x3, "read back control flags");

    //
    dut->final();
    delete dut;
}

// status inputs must appear at their respective addresses
static void test_status_read(){
    std::printf("TEST5: status regs reflect actual pipeline inputs\n");
    Vtop_csr *dut = fresh_dut();

    dut->best_bid_price = 1230000;
    dut->best_bid_shares = 500;
    dut->best_ask_price = 1230500;
    dut->best_ask_shares = 300;
    dut->spread = 500;
    dut->fire_count = 7;
    dut->packet_count = 40;
    dut->gap_count = 6;
    dut->miss_count = 2;
    dut->overflow_count = 0;
    dut->level_collision_count = 0;
    dut->fire_latency_cycles = 42;
    dut->fire_latency_min = 42;
    dut->fire_latency_max = 47;
    dut->packet_latency_cycles = 103;
    dut->trading_state = 'H';
    dut->nasdaq_op_halted = 1;
    dut->symbol_trading = 0;

    dut->eval();

    check(read_status(dut, REG_FIRE_LATENCY), 42, "fire_latency_cycles");
    check(read_status(dut, REG_LATENCY_MIN), 42, "latency_min");
    check(read_status(dut, REG_LATENCY_MAX), 47, "latency_max");
    check(read_status(dut, REG_BEST_BID_PRICE), 1230000, "best_bid_price");
    check(read_status(dut, REG_BEST_BID_SHARES), 500, "best_bid_shares");
    check(read_status(dut, REG_BEST_ASK_PRICE), 1230500, "best_ask_price");
    check(read_status(dut, REG_BEST_ASK_SHARES), 300, "best_ask_shares");
    check(read_status(dut, REG_SPREAD), 500, "spread");
    check(read_status(dut, REG_FIRE_COUNT), 7, "fire_count");
    check(read_status(dut, REG_PACKET_COUNT), 40, "packet_count");
    check(read_status(dut, REG_GAP_COUNT), 6, "gap_count");
    check(read_status(dut, REG_MISS_COUNT), 2, "miss_count");
    check(read_status(dut, REG_PACKET_LATENCY), 103, "packet_latency_cycles");
    check(read_status(dut, REG_SYMBOL_STATE), (1 << 8) | 'H', "state 'H' in [7:0], op halt in [8], not trading [9]");

    dut->trading_state = 'T';
    dut->nasdaq_op_halted = 0;
    dut->symbol_trading = 1;
    dut->eval();
    check(read_status(dut, REG_SYMBOL_STATE), (1 << 9) | 'T', "state 'T', trading allowed in [9]");

    dut->book_ok = 1;
    dut->eval();
    check(read_status(dut, REG_SYMBOL_STATE), (1 << 10) | (1 << 9) | 'T', "book ok in [10]");

    dut->book_clearing = 1;
    dut->eval();
    check(read_status(dut, REG_SYMBOL_STATE), (1 << 11) | (1 << 10) | (1 << 9) | 'T', "book clearing in [11]");

    //
    dut->final();
    delete dut;
}

// writing a RO addr must be a not allowed (silently) and reading an unmapped should return 0
static void test_unmapped_addr(){
    std::printf("TEST6: unmapped and RO addresses work as planned\n");
    Vtop_csr *dut = fresh_dut();

    dut->fire_count = 3;
    dut->eval();

    axi_write(dut, REG_FIRE_COUNT, 0xFFFFFFFF);
    check(read_status(dut, REG_FIRE_COUNT), 3, "RO reg unchanged by the write");
    check(axi_read(dut, 0xFC), 0, "unmapped address reads 0");
    check(dut->s_axi_rresp, 0, "unmapped read still has OKAY");
    axi_write(dut, REG_TRIGGER_PRICE, 789);
    axi_write(dut, 0xFC, 0x12345678);
    axi_write(dut, REG_COMMIT, 1);
    check(dut->cfg_trigger_price, 789, "unmapped write didn't corrupt things");

    //
    dut->final();
    delete dut;
}

// AW and W are independent so we commit once both are latched (doesn't matter which is first)
static void test_write_split_channels(){
    std::printf("TEST7: AW/W independence\n");
    Vtop_csr *dut = fresh_dut();

    dut->s_axi_awaddr = REG_TRIGGER_PRICE;
    dut->s_axi_awvalid = 1;
    dut->s_axi_bready = 1;
    dut->eval();

    check(dut->s_axi_awready, 1, "slave accepts addr");
    tick(dut);
    dut->s_axi_awvalid = 0;

    dut->eval();
    check(dut->s_axi_awready, 0, "refuse 2nd addr while holding one");
    for (int i = 0; i < 5; i++){
        tick(dut);
        check(dut->s_axi_bvalid, 0, "no response with only the address");
    }


    dut->s_axi_wdata = 123456;
    dut->s_axi_wstrb = 0xF; // write all bytes
    dut->s_axi_wvalid = 1;

    dut->eval();
    tick(dut);
    dut->s_axi_wvalid = 0;
    for (int i = 0; i < 5; i++){
        tick(dut);
    }

    dut->s_axi_bready = 0;
    axi_write(dut, REG_COMMIT, 1);
    check(dut->cfg_trigger_price, 123456, "the write goes through once both data and addr arrived");

    //
    dut->final();
    delete(dut);
}

// a sequence gap trips the kill switch, and only software re-arming clears it
static void test_gap_trips_kill_switch(){
    std::printf("TEST9: a sequence gap disarms until software clears it and re-arms\n");
    Vtop_csr *dut = fresh_dut();

    axi_write(dut, REG_SIDE, 1); // buy
    axi_write(dut, REG_COMMIT, 1);
    axi_write(dut, REG_CONTROL, 0x1); // armed
    check(dut->cfg_armed, 1, "armed");

    dut->gap_detected = 1; // 1 cycle pulse like the deframer
    tick(dut);
    dut->gap_detected = 0;
    tick(dut);
    check(dut->cfg_armed, 0, "gap disarmed it");
    check(dut->cfg_side, 1, "side untouched");
    check(axi_read(dut, REG_CONTROL), 0x6, "[2] says a gap did it, [1] side kept");

    axi_write(dut, REG_CONTROL, 0x4); // clear the gap bit
    axi_write(dut, REG_CONTROL, 0x1);
    check(dut->cfg_armed, 1, "software re-armed");
    check(axi_read(dut, REG_CONTROL), 0x3, "gap bit is gone");

    // gap in the EXACT cycle a re-arm commits: the gap has to win (fail closed)
    axi_write(dut, REG_CONTROL, 0x0);
    dut->s_axi_awaddr = REG_CONTROL;
    dut->s_axi_awvalid = 1;
    dut->s_axi_wdata = 0x1;
    dut->s_axi_wstrb = 0xF;
    dut->s_axi_wvalid = 1;
    dut->s_axi_bready = 1;
    dut->eval();
    tick(dut); // AW and W both latched on this edge
    dut->s_axi_awvalid = 0;
    dut->s_axi_wvalid = 0;
    dut->gap_detected = 1;
    tick(dut); // the write commits on this edge, same edge as the gap
    dut->gap_detected = 0;
    check(dut->cfg_armed, 0, "a gap in the same cycle as the re-arm still wins");
    check(axi_read(dut, REG_CONTROL), 0x6, "and the gap bit is set");

    //
    dut->final();
    delete dut;
}

// one-shot: every fire disarms, so the same order can't go out again until software looks and re-arms
static void test_fire_disarms(){
    std::printf("TEST10: a fire disarms until software re-arms\n");
    Vtop_csr *dut = fresh_dut();

    axi_write(dut, REG_SIDE, 1); // buy
    axi_write(dut, REG_COMMIT, 1);
    axi_write(dut, REG_CONTROL, 0x1); // armed
    dut->order_fire = 1; // 1 cycle pulse like trade_signal
    tick(dut);
    dut->order_fire = 0;
    check(dut->cfg_armed, 0, "disarmed right after the fire");
    check(dut->cfg_side, 1, "side untouched");
    check(axi_read(dut, REG_CONTROL), 0xA, "[3] says a fire did it, [1] side kept");

    axi_write(dut, REG_CONTROL, 0x8); // clear the fire bit
    axi_write(dut, REG_CONTROL, 0x1);
    check(dut->cfg_armed, 1, "software re-armed");
    check(axi_read(dut, REG_CONTROL), 0x3, "fire bit is gone");

    // gap and fire bits are separate
    dut->gap_detected = 1;
    dut->order_fire = 1;
    tick(dut);
    dut->gap_detected = 0;
    dut->order_fire = 0;
    check(axi_read(dut, REG_CONTROL), 0xE, "both bits set");
    axi_write(dut, REG_CONTROL, 0x8);
    check(axi_read(dut, REG_CONTROL), 0x6, "clearing the fire leaves the gap");
    axi_write(dut, REG_CONTROL, 0x4);
    axi_write(dut, REG_CONTROL, 0x1);
    check(axi_read(dut, REG_CONTROL), 0x3, "both cleared, armed again");

    // a fire in the EXACT cycle a re-arm commits still disarms
    axi_write(dut, REG_CONTROL, 0x0);
    dut->s_axi_awaddr = REG_CONTROL;
    dut->s_axi_awvalid = 1;
    dut->s_axi_wdata = 0x1;
    dut->s_axi_wstrb = 0xF;
    dut->s_axi_wvalid = 1;
    dut->s_axi_bready = 1;
    dut->eval();
    tick(dut);
    dut->s_axi_awvalid = 0;
    dut->s_axi_wvalid = 0;
    dut->order_fire = 1;
    tick(dut);
    dut->order_fire = 0;
    check(dut->cfg_armed, 0, "a fire in the same cycle as the re-arm still wins");

    dut->final();
    delete dut;
}

// a packet whose framing broke can lose msgs with no sequence gap to show it, so it disarms like a gap
static void test_frame_error_disarms(){
    std::printf("TEST11: a framing error disarms until software re-arms, and the new counters read back\n");
    Vtop_csr *dut = fresh_dut();

    axi_write(dut, REG_SIDE, 1); // buy
    axi_write(dut, REG_COMMIT, 1);
    axi_write(dut, REG_CONTROL, 0x1);
    dut->frame_error = 1;
    tick(dut);
    dut->frame_error = 0;
    check(dut->cfg_armed, 0, "disarmed");
    check(axi_read(dut, REG_CONTROL), 0x12, "[4] says bad framing did it, [1] side kept");
    axi_write(dut, REG_CONTROL, 0x10);
    axi_write(dut, REG_CONTROL, 0x1);
    check(axi_read(dut, REG_CONTROL), 0x3, "cleared, armed again");

    dut->dup_count = 17;
    dut->msg_error_count = 4;
    dut->eval();
    check(read_status(dut, REG_DUP_COUNT), 17, "dup_count");
    check(read_status(dut, REG_MSG_ERROR_COUNT), 4, "msg_error_count");

    dut->final();
    delete dut;
}

// make sure we handle receiving data first or address first
static void test_write_data_first(){
    std::printf("TEST8: W arrive before AW\n");
    Vtop_csr *dut = fresh_dut();

    dut->s_axi_wdata = 654321;
    dut->s_axi_wstrb = 0xF;
    dut->s_axi_wvalid = 1;
    dut->s_axi_bready = 1;

    dut->eval();
    check(dut->s_axi_wready, 1, "slave accepts data");
    tick(dut);
    dut->s_axi_wvalid = 0;
    
    dut->eval();
    check(dut->s_axi_wready, 0, "refuse more data when holding some already");

    for (int i = 0; i < 5; i++){
        tick(dut);
        check(dut->s_axi_bvalid, 0, "no response with only the data");
    }

    dut->s_axi_awaddr = REG_TRIGGER_PRICE;
    dut->s_axi_awvalid = 1;
    dut->eval();
    tick(dut);
    dut->s_axi_awvalid = 0;

    for (int i = 0; i < 5; i++){
        tick(dut);
    }
    dut->s_axi_bready = 0;
    axi_write(dut, REG_COMMIT, 1);
    check(dut->cfg_trigger_price, 654321, "the write goes through when addr catches up too");

    dut->final();
    delete dut;
}

// the trigger price was picked for the old symbol, so it can't stay live on the new one
static void test_symbol_change_disarms(){
    std::printf("TEST12: changing the symbol disarms\n");
    Vtop_csr *dut = fresh_dut();

    axi_write(dut, REG_STOCK_LOCATE, 1);
    axi_write(dut, REG_COMMIT, 1);
    axi_write(dut, REG_CONTROL, 0x1);
    check(dut->cfg_armed, 1, "armed");
    axi_write(dut, REG_STOCK_LOCATE, 2);
    check(dut->cfg_armed, 1, "still armed, the switch hasn't happened yet");
    check(dut->cfg_stock_locate, 1, "still on the old symbol");
    axi_write(dut, REG_COMMIT, 1);
    check(dut->cfg_armed, 0, "a new symbol disarms");
    check(dut->cfg_stock_locate, 2, "and the switch went through");
    axi_write(dut, REG_CONTROL, 0x1);
    check(dut->cfg_armed, 1, "software can re-arm");

    dut->final();
    delete dut;
}

// arming used to wipe the trip bits, so one that landed right before the arm write went unseen
static void test_no_arming_over_a_trip(){
    std::printf("TEST13: can't arm until software clears what tripped\n");
    for (uint32_t bit : {0x4, 0x8, 0x10, 0x20, 0x40}){ // gap, fire, framing, another session, risk gate
        Vtop_csr *dut = fresh_dut();
        check(axi_read(dut, REG_CONTROL), 0x0, "software looks, nothing tripped");
        dut->gap_detected = bit == 0x4;
        dut->order_fire = bit == 0x8;
        dut->frame_error = bit == 0x10;
        dut->session_error = bit == 0x20;
        dut->order_blocked = bit == 0x40;
        tick(dut);
        dut->gap_detected = 0;
        dut->order_fire = 0;
        dut->order_blocked = 0;
        dut->session_error = 0;
        dut->frame_error = 0;
        axi_write(dut, REG_CONTROL, 0x1); // too late, it didn't see that
        check(dut->cfg_armed, 0, "refuses to arm");
        check(axi_read(dut, REG_CONTROL), bit, "and still says why");
        axi_write(dut, REG_CONTROL, bit | 0x1); // clear and arm in 1 write would skip looking again
        check(dut->cfg_armed, 0, "1 write can't clear and arm");
        check(axi_read(dut, REG_CONTROL), 0x0, "it did clear");
        axi_write(dut, REG_CONTROL, 0x1);
        check(dut->cfg_armed, 1, "arms once it's clear");

        dut->final();
        delete dut;
    }
}

static void test_byte_enables(){
    std::printf("TEST14: only the bytes wstrb marks get written\n");
    Vtop_csr *dut = fresh_dut();

    axi_write(dut, REG_TRIGGER_PRICE, 0x11223344);
    axi_write(dut, REG_TRIGGER_PRICE, 0xAABBCCDD, 0x5); // bytes 0 and 2
    axi_write(dut, REG_STOCK_LOCATE, 0x1234);
    axi_write(dut, REG_STOCK_LOCATE, 0xFFFFFF77, 0x1);
    axi_write(dut, REG_SIDE, 1);
    axi_write(dut, REG_SIDE, 0, 0xE); // bit 0 isn't in any of these bytes
    axi_write(dut, REG_COMMIT, 1, 0xE);
    check(dut->cfg_trigger_price, 0, "not a commit without byte 0");
    axi_write(dut, REG_COMMIT, 1);
    check(dut->cfg_trigger_price, 0x11BB33DD, "price mixes the 2 writes");
    check(dut->cfg_stock_locate, 0x1277, "locate keeps its top byte");
    check(dut->cfg_side, 1, "side untouched");
    axi_write(dut, REG_CONTROL, 0x1, 0xE);
    check(dut->cfg_armed, 0, "not armed without byte 0");
    axi_write(dut, REG_CONTROL, 0x1);
    axi_write(dut, REG_CONTROL, 0x0, 0x0);
    check(dut->cfg_armed, 1, "a write with no bytes does nothing");

    dut->final();
    delete dut;
}

static void test_restart(){
    std::printf("TEST15: a restart is 1 pulse, and it disarms\n");
    Vtop_csr *dut = fresh_dut();

    axi_write(dut, REG_CONTROL, 0x1);
    axi_write(dut, REG_RESTART, 0); // bit 0 is low, so not a restart
    axi_write(dut, REG_RESTART, 1, 0xE); // and neither is this, byte 0 isn't marked
    check(dut->cfg_armed, 1, "still armed");

    dut->s_axi_awaddr = REG_RESTART;
    dut->s_axi_awvalid = 1;
    dut->s_axi_wdata = 1;
    dut->s_axi_wstrb = 0xF;
    dut->s_axi_wvalid = 1;
    dut->s_axi_bready = 1;
    int pulses = 0;
    for (int i = 0; i < 10; i++){
        tick(dut);
        dut->s_axi_awvalid = 0;
        dut->s_axi_wvalid = 0;
        if (dut->restart){
            pulses++;
            check(dut->cfg_armed, 0, "disarmed by the time the pulse is out");
        }
    }
    check(pulses, 1, "1 cycle long");

    dut->final();
    delete dut;
}

// software reads 1 register at a time, and these all moved in between
static void test_snapshot(){
    std::printf("TEST16: status only changes on a snapshot, all of it at once\n");
    Vtop_csr *dut = fresh_dut();

    dut->best_bid_price = 1230000;
    dut->best_ask_price = 1230500;
    dut->msg_error_count = 1;
    check(axi_read(dut, REG_BEST_BID_PRICE), 0, "nothing until the 1st snapshot");
    axi_write(dut, REG_SNAPSHOT, 1);
    check(axi_read(dut, REG_BEST_BID_PRICE), 1230000, "bid");
    dut->best_bid_price = 1229000;
    dut->best_ask_price = 1229500;
    dut->msg_error_count = 2;
    axi_write(dut, REG_SNAPSHOT, 0); // not a snapshot
    check(axi_read(dut, REG_BEST_ASK_PRICE), 1230500, "ask from the same moment as the bid");
    check(axi_read(dut, REG_MSG_ERROR_COUNT), 1, "counters too");
    axi_write(dut, REG_SNAPSHOT, 1);
    check(axi_read(dut, REG_BEST_ASK_PRICE), 1229500, "a new one has the new ask");
    check(axi_read(dut, REG_MSG_ERROR_COUNT), 2, "and the new count");

    // the arm bit and what tripped can't wait for a snapshot
    dut->gap_detected = 1;
    tick(dut);
    dut->gap_detected = 0;
    check(axi_read(dut, REG_CONTROL), 0x4, "control is always live");

    dut->final();
    delete dut;
}

static constexpr int NUM_REGS = 64; // 8b address, 4 bytes each
static bool is_setting(uint32_t reg){
    return (reg >= 1 && reg <= 6) || (reg >= 28 && reg <= 34);
}
static bool is_status(uint32_t reg){
    return (reg >= 8 && reg <= 25) || (reg >= 35 && reg <= 38);
}

// what the registers should hold, written from the rules and not from the RTL
// a write counts once its response shows up, so an early, late, lost or repeated one doesn't match
struct CsrModel {
    uint32_t staged[NUM_REGS] = {}; // by register number: 1 price, 2 shares, 3 spread, 4 size, 5 locate, 6 side, 28 to 34 the risk limits
    uint32_t in_use[NUM_REGS] = {};
    bool armed = false;
    uint32_t trips = 0; // [2] gap [3] fire [4] framing [5] another session [6] risk gate, same spots as REG_CONTROL
    uint32_t held[NUM_REGS] = {}; // status at the last snapshot, by register number
    bool restart = false;
    bool load = false;
    bool new_position = false;
    bool position_written = false; // since the last commit

    // status is what was on the ports when the write happened
    void write(uint32_t reg, uint32_t data, uint8_t strb, const uint32_t *status){
        uint32_t mask = 0;
        for (int b = 0; b < 4; b++){
            if (strb >> b & 1){
                mask |= 0xFFu << (8 * b);
            }
        }
        data &= mask;
        if (reg == 0 && (strb & 1)){
            armed = (data & 1) && !trips;
            trips &= ~data;
        }
        else if (is_setting(reg)){
            uint32_t width = reg == 5 ? 0xFFFF : reg == 6 ? 0x1 : 0xFFFFFFFF;
            staged[reg] = ((staged[reg] & ~mask) | data) & width;
            position_written = position_written || (reg == 28 && strb != 0);
        }
        else if (reg == 7 && (data & 1)){
            for (int i = 0; i < NUM_REGS; i++){
                in_use[i] = staged[i];
            }
            armed = false;
            load = true;
            new_position = position_written;
            position_written = false;
        }
        else if (reg == 26 && (data & 1)){
            restart = true;
            armed = false;
        }
        else if (reg == 27 && (data & 1)){
            for (int i = 0; i < NUM_REGS; i++){
                held[i] = status[i];
            }
        }
    }
    void events(bool gap, bool fire, bool framing, bool session, bool risk){
        uint32_t hit = (gap ? 0x4 : 0) | (fire ? 0x8 : 0) | (framing ? 0x10 : 0) | (session ? 0x20 : 0) | (risk ? 0x40 : 0);
        trips |= hit;
        armed = armed && !hit;
    }
    uint32_t control() const {
        return trips | in_use[6] << 1 | (armed ? 1 : 0);
    }
};

// every rule has to come up at least once, or it wasn't tested
struct Seen {
    const char *rule;
    uint64_t count = 0;
};

static void test_random_against_model(uint32_t seed){
    std::printf("TEST17: random traffic against the rules, seed %u\n", seed);
    Vtop_csr *dut = fresh_dut();
    std::mt19937 rng(seed);
    auto one_in = [&](uint32_t n){ return rng() % n == 0; };
    int failures_before = failures;

    struct Write { uint32_t data; uint8_t strb; };
    CsrModel model;
    std::deque<uint32_t> addrs; // accepted, waiting for their other half or response
    std::deque<Write> datas;
    std::deque<uint32_t> reads; // what each accepted read should come back with
    uint64_t writes_in = 0, writes_out = 0, reads_in = 0, reads_out = 0;
    int write_wait = 0, read_wait = 0;
    int addr_lead = 0;

    Seen b_stall{"R1 B stalled"}, r_stall{"R1 R stalled"}, addr_first{"R3 address first"}, data_first{"R3 data first"},
        no_gaps{"R5 write with no gaps or stalls"}, read_past_b{"R6 read done during a B stall"}, write_past_r{"R6 write done during an R stall"},
        part_strb{"R8 partial write"}, status_read{"R10 status read"}, status_moved{"R24 status read after it moved on"}, snapshots{"R24 snapshot"}, restarts{"R23 restart"}, restart_armed{"R23 restart while armed"}, ro_write{"R11 write to RO or unmapped"}, unmapped_read{"R11 read of unmapped"},
        stage_and_read{"R12 setting read while it's staged"}, commits{"R13 commit"}, commit_armed{"R14 commit while armed"}, commit_zero{"R15 commit with 0"}, new_positions{"R25 commit with a new position"}, old_positions{"R25 commit without one"},
        arms{"R17 armed"}, disarms{"R17 disarmed by a write"}, trip_armed{"R18 tripped while armed"}, trip_many{"R18 2+ trips at once"}, trip_vs_arm{"R19 trip in the same cycle as an arm"},
        refused{"R20 arm refused over a trip"}, clears{"R20 trip cleared"}, resets{"R21 reset"}, reset_mid{"R22 reset in the middle of a transaction"};

    static constexpr int CYCLES = 60000;
    static constexpr int DRAIN = 50; // way more than any response takes, so nothing should be left
    static constexpr int MAX_WAIT = 4; // a response has to show up within this many cycles
    for (int cycle = 0; cycle < CYCLES + DRAIN && failures - failures_before < 5; cycle++){
        bool drain = cycle >= CYCLES;
        int mode = cycle / 500 % 4; // 0 = no gaps or stalls, 1 = random, 2 = slow software, 3 = mostly idle
        uint32_t gap = mode == 0 ? 1 : mode == 3 ? 20 : 3;
        uint32_t stall = mode == 0 ? 0 : mode == 2 ? 8 : 2;

        dut->clk = 0;
        dut->rst_n = drain || !one_in(1500);
        // a valid that hasn't been taken has to stay up with the same contents
        if (!dut->s_axi_awvalid && !drain && one_in(gap)){
            dut->s_axi_awvalid = 1;
            dut->s_axi_awaddr = (one_in(5) ? rng() % 64 : one_in(4) ? 26 + rng() % 2 : one_in(4) ? 28 + rng() % 7 : rng() % 8) * 4;
        }
        if (!dut->s_axi_wvalid && !drain && one_in(gap)){
            dut->s_axi_wvalid = 1;
            uint32_t kind = rng() % 6;
            dut->s_axi_wdata = kind < 2 ? 1 : kind == 2 ? 0x7C : kind == 3 ? 0 : rng();
            dut->s_axi_wstrb = one_in(5) ? rng() % 16 : 0xF;
        }
        if (drain && addrs.size() + dut->s_axi_awvalid != datas.size() + dut->s_axi_wvalid){ // let a half finished write finish
            if (addrs.size() + dut->s_axi_awvalid > datas.size() + dut->s_axi_wvalid){
                dut->s_axi_wvalid = 1;
            }
            else {
                dut->s_axi_awvalid = 1;
            }
        }
        if (!dut->s_axi_arvalid && !drain && one_in(gap)){
            dut->s_axi_arvalid = 1;
            dut->s_axi_araddr = (one_in(2) ? rng() % 64 : one_in(4) ? 28 + rng() % 7 : rng() % 8) * 4;
        }
        dut->s_axi_bready = drain || stall == 0 || one_in(stall);
        dut->s_axi_rready = drain || stall == 0 || one_in(stall);
        uint32_t events = mode == 0 ? 400 : 40;
        // a trip on the same edge as an arm is the tightest case, so aim for it
        bool arming = !addrs.empty() && !datas.empty() && addrs.front() == 0 && (datas.front().strb & datas.front().data & 1);
        if (arming){
            events = 8;
        }
        dut->gap_detected = one_in(events);
        dut->order_fire = one_in(events);
        dut->frame_error = one_in(events) || (dut->gap_detected && one_in(3));

        dut->session_error = one_in(events);
        dut->order_blocked = one_in(events);

        // a different number on every status port every cycle
        uint32_t st[NUM_REGS] = {};
        for (int i = 0; i < NUM_REGS; i++){
            st[i] = is_status(i) ? rng() : 0;
        }
        st[23] &= 0x1FFF;
        st[36] &= 0xFF;
        dut->best_bid_price = st[8]; dut->best_bid_shares = st[9]; dut->best_ask_price = st[10]; dut->best_ask_shares = st[11];
        dut->spread = st[12]; dut->fire_count = st[13]; dut->packet_count = st[14]; dut->gap_count = st[15];
        dut->miss_count = st[16]; dut->overflow_count = st[17]; dut->level_collision_count = st[18]; dut->fire_latency_cycles = st[19];
        dut->fire_latency_min = st[20]; dut->fire_latency_max = st[21]; dut->packet_latency_cycles = st[22];
        dut->trading_state = st[23] & 0xFF; dut->nasdaq_op_halted = st[23] >> 8 & 1; dut->symbol_trading = st[23] >> 9 & 1;
        dut->book_ok = st[23] >> 10 & 1; dut->book_clearing = st[23] >> 11 & 1; dut->book_from_open = st[23] >> 12 & 1;
        dut->dup_count = st[24]; dut->msg_error_count = st[25];
        dut->blocked_count = st[35]; dut->block_reason = st[36]; dut->sent_buys = st[37]; dut->sent_sells = st[38];
        dut->eval();

        bool aw = dut->s_axi_awvalid && dut->s_axi_awready;
        bool w = dut->s_axi_wvalid && dut->s_axi_wready;
        bool ar = dut->s_axi_arvalid && dut->s_axi_arready;
        bool b_was = dut->s_axi_bvalid, b = b_was && dut->s_axi_bready;
        bool r_was = dut->s_axi_rvalid, r = r_was && dut->s_axi_rready;
        uint32_t rdata_was = dut->s_axi_rdata;
        uint32_t ar_reg = dut->s_axi_araddr >> 2;
        // a read gives what was there the cycle it got accepted
        uint32_t want = ar_reg == 0 ? model.control() : is_setting(ar_reg) ? model.in_use[ar_reg] : is_status(ar_reg) ? model.held[ar_reg] : 0;

        dut->clk = 1;
        dut->eval();
        model.restart = false; // all 1 cycle long
        model.load = false;
        model.new_position = false;

        if (!dut->rst_n){
            resets.count++;
            reset_mid.count += !addrs.empty() || !datas.empty() || !reads.empty() || b_was || r_was;
            model = CsrModel();
            addrs.clear();
            datas.clear();
            reads.clear();
            writes_in = writes_out = reads_in = reads_out = 0;
            write_wait = read_wait = 0;
            check(dut->s_axi_bvalid, 0, "R21 bvalid low in reset");
            check(dut->s_axi_rvalid, 0, "R21 rvalid low in reset");
            dut->s_axi_awvalid = 0;
            dut->s_axi_wvalid = 0;
            dut->s_axi_arvalid = 0;
        }
        else {
            if (aw){
                addrs.push_back(dut->s_axi_awaddr >> 2);
                writes_in++;
            }
            if (w){
                datas.push_back({dut->s_axi_wdata, (uint8_t)dut->s_axi_wstrb});
            }
            addr_lead = (int)addrs.size() - (int)datas.size();
            addr_first.count += addr_lead > 0;
            data_first.count += addr_lead < 0;
            if (ar){
                reads.push_back(want);
                reads_in++;
                status_read.count += is_status(ar_reg);
                status_moved.count += is_status(ar_reg) && model.held[ar_reg] != 0 && model.held[ar_reg] != st[ar_reg];
                unmapped_read.count += ar_reg >= 39;
                stage_and_read.count += is_setting(ar_reg) && model.staged[ar_reg] != model.in_use[ar_reg];
            }

            // responses: held while stalled, 1 per request, in order
            if (b_was && !b){
                b_stall.count++;
                check(dut->s_axi_bvalid, 1, "R1 bvalid held");
            }
            bool applied_arm = false;
            if (dut->s_axi_bvalid && (!b_was || b)){
                no_gaps.count += mode == 0;
                if (addrs.empty() || datas.empty()){
                    check(0, 1, "R4/R5 a response with no whole write behind it");
                }
                else {
                    uint32_t reg = addrs.front();
                    Write wr = datas.front();
                    addrs.pop_front();
                    datas.pop_front();
                    writes_out++;
                    bool on = (wr.strb & 1) && (wr.data & 1);
                    part_strb.count += wr.strb != 0xF;
                    ro_write.count += is_status(reg) || reg >= 39;
                    new_positions.count += reg == 7 && on && model.position_written;
                    old_positions.count += reg == 7 && on && !model.position_written;
                    snapshots.count += reg == 27 && on;
                    restarts.count += reg == 26 && on;
                    restart_armed.count += reg == 26 && on && model.armed;
                    commits.count += reg == 7 && on;
                    commit_armed.count += reg == 7 && on && model.armed;
                    commit_zero.count += reg == 7 && !on;
                    refused.count += reg == 0 && on && model.trips;
                    clears.count += reg == 0 && (wr.strb & 1) && (wr.data & model.trips);
                    disarms.count += reg == 0 && (wr.strb & 1) && !on && model.armed;
                    write_past_r.count += r_was && !r;
                    model.write(reg, wr.data, wr.strb, st);
                    applied_arm = reg == 0 && on && model.armed;
                    arms.count += applied_arm;
                }
            }
            if (r_was && !r){
                r_stall.count++;
                check(dut->s_axi_rvalid, 1, "R1 rvalid held");
                check(dut->s_axi_rdata, rdata_was, "R1 rdata held");
            }
            if (dut->s_axi_rvalid && (!r_was || r)){
                if (reads.empty()){
                    check(0, 1, "R5 read data nobody asked for");
                }
                else {
                    check(dut->s_axi_rdata, reads.front(), "R7/R10/R11/R12 read data");
                    reads.pop_front();
                    reads_out++;
                    read_past_b.count += b_was && !b;
                }
            }
            check(dut->s_axi_bvalid ? dut->s_axi_bresp : 0, 0, "R9 bresp OKAY");
            check(dut->s_axi_rvalid ? dut->s_axi_rresp : 0, 0, "R9 rresp OKAY");

            // events land after the write, so they win
            int hits = dut->gap_detected + dut->order_fire + dut->frame_error + dut->session_error + dut->order_blocked;
            trip_armed.count += hits && model.armed;
            trip_many.count += hits > 1;
            trip_vs_arm.count += hits && applied_arm;
            model.events(dut->gap_detected, dut->order_fire, dut->frame_error, dut->session_error, dut->order_blocked);

            // nothing gets stuck. a write may wait on a response software hasn't taken, a read never waits on a write
            write_wait = !addrs.empty() && !datas.empty() && !dut->s_axi_bvalid ? write_wait + 1 : 0;
            read_wait = !reads.empty() && !dut->s_axi_rvalid ? read_wait + 1 : 0;
            check(write_wait <= MAX_WAIT, 1, "R2 write response is late");
            check(read_wait <= MAX_WAIT, 1, "R2/R6 read response is late");
            // taken, so it can drop or change
            dut->s_axi_awvalid = dut->s_axi_awvalid && !aw;
            dut->s_axi_wvalid = dut->s_axi_wvalid && !w;
            dut->s_axi_arvalid = dut->s_axi_arvalid && !ar;
        }

        check(dut->cfg_armed, model.armed, "R14/R17-R21 armed");
        check(dut->restart, model.restart, "R23 restart pulse");
        check(dut->cfg_trigger_price, model.in_use[1], "R12-R16 price");
        check(dut->cfg_order_shares, model.in_use[2], "R12-R16 shares");
        check(dut->cfg_spread_max, model.in_use[3], "R12-R16 spread");
        check(dut->cfg_size_min, model.in_use[4], "R12-R16 size");
        check(dut->cfg_stock_locate, model.in_use[5], "R12-R16 locate");
        check(dut->cfg_side, model.in_use[6], "R12-R16 side");
        check(dut->cfg_position, model.in_use[28], "R12-R16 position");
        check(dut->cfg_max_position, model.in_use[29], "R12-R16 max position");
        check(dut->cfg_max_shares, model.in_use[30], "R12-R16 max shares");
        check(dut->cfg_price_band, model.in_use[31], "R12-R16 price band");
        check(dut->cfg_min_gap, model.in_use[32], "R12-R16 min gap");
        check(dut->cfg_max_orders, model.in_use[33], "R12-R16 max orders");
        check(dut->cfg_window, model.in_use[34], "R12-R16 window");
        check(dut->cfg_load, model.load, "R25 load pulse");
        check(dut->cfg_new_position, model.new_position, "R25 new position");
        if (failures != failures_before){
            std::printf("    seed %u, cycle %d\n", seed, cycle);
        }
    }
    check(addrs.size() + datas.size() + reads.size(), 0, "R5 something never got a response");
    check(writes_out, writes_in, "R5 1 response per write");
    check(reads_out, reads_in, "R5 1 response per read");
    for (const Seen &s : {b_stall, r_stall, addr_first, data_first, no_gaps, read_past_b, write_past_r, part_strb, status_read, status_moved, snapshots, restarts, restart_armed, ro_write, unmapped_read,
                          stage_and_read, commits, commit_armed, commit_zero, new_positions, old_positions, arms, disarms, trip_armed, trip_many, trip_vs_arm, refused, clears, resets, reset_mid}){
        if (seed == 1){
            std::printf("    %-42s %llu\n", s.rule, (unsigned long long)s.count);
        }
        check(s.count > 0, 1, s.rule);
    }

    dut->final();
    delete dut;
}

int main(int argc, char **argv){
    Verilated::commandArgs(argc, argv);

    test_reset_safe();
    test_write_drives_cfg();
    test_ctrl_bits();
    test_readback();
    test_status_read();
    test_unmapped_addr();
    test_write_split_channels();
    test_write_data_first();
    test_gap_trips_kill_switch();
    test_fire_disarms();
    test_frame_error_disarms();
    test_symbol_change_disarms();
    test_no_arming_over_a_trip();
    test_byte_enables();
    test_restart();
    test_snapshot();
    for (uint32_t seed = 1; seed <= 5; seed++){
        test_random_against_model(seed);
    }

    std::printf("\n%s (Failures: %d)\n",
                failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}