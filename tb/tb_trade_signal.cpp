/*
rm -rf obj_dir
verilator --cc --exe --build -j 0 --assert +define+SIM --top-module trade_signal rtl/msg_pkg.sv rtl/trade_signal.sv tb/tb_trade_signal.cpp
./obj_dir/Vtrade_signal
*/

#include "Vtrade_signal.h"
#include <verilated.h>
#include <cstdio>
#include <cstdint>
#include <random>
#include <string>
#include "contracts.hpp"

static int failures = 0;
static constexpr int RESET_CYCLES = 5;
static constexpr uint32_t ASK_EMPTY = 0xFFFFFFFF;
static constexpr uint32_t BID_EMPTY = 0;

static void tick(Vtrade_signal *dut){
    REQUIRES(dut != nullptr);
    //

    dut->clk = 0;
    dut->eval();
    dut->clk = 1;
    dut->eval();

    //
    ENSURES(dut->clk == 1);
}

static void reset(Vtrade_signal *dut){
    REQUIRES(dut != nullptr);
    //

    dut->rst_n = 0;
    dut->book_valid = 0;
    dut->cfg_armed = 0;
    dut->cfg_side = 0;
    dut->cfg_trigger_price = 0;
    dut->cfg_order_shares = 0;
    dut->cfg_spread_max = 0;
    dut->cfg_size_min = 0;
    dut->best_bid_price = BID_EMPTY;
    dut->best_ask_price = ASK_EMPTY;
    dut->best_bid_shares = 0;
    dut->best_ask_shares = 0;
    dut->book_ok = 1;
    dut->symbol_trading = 1; // the book decides this (blocked until H 'T'), here it's on so the other gates get tested alone

    for (int i = 0; i < RESET_CYCLES; i++){
        tick(dut);
    }
    
    dut->rst_n = 1;
    tick(dut);

    //
    ENSURES(dut->rst_n == 1);
    ENSURES(dut->order_fire == 0);
}

static void check(uint64_t actual, uint64_t expected, const char *name){
    REQUIRES(name != nullptr);
    //
    
    if (actual != expected){
        std::printf("FAIL %-32s got: 0x%llx, expected: 0x%llx\n",
                    name, (unsigned long long)actual, (unsigned long long)expected);
        failures++;
    }
}

static Vtrade_signal *fresh_dut(){
    Vtrade_signal *dut = new Vtrade_signal;
    reset(dut);

    ENSURES(dut != nullptr);
    return dut;
}

static void preload(
    Vtrade_signal *dut,
    bool armed,
    bool side,
    uint32_t trigger_price,
    uint32_t order_shares,
    uint32_t spread_max,
    uint32_t size_min
){
    REQUIRES(dut != nullptr);
    //

    dut->cfg_armed = armed ? 1 : 0;
    dut->cfg_side = side ? 1 : 0;
    dut->cfg_trigger_price = trigger_price;
    dut->cfg_order_shares = order_shares;
    dut->cfg_spread_max = spread_max;
    dut->cfg_size_min = size_min;
}

static bool market_update(
    Vtrade_signal *dut,
    uint32_t bid_price,
    uint32_t bid_shares,
    uint32_t ask_price,
    uint32_t ask_shares
){
    REQUIRES(dut != nullptr);
    REQUIRES(dut->rst_n == 1);
    //
    dut->best_bid_price = bid_price;
    dut->best_bid_shares = bid_shares;
    dut->best_ask_price = ask_price;
    dut->best_ask_shares = ask_shares;

    dut->book_valid = 1;
    tick(dut);
    dut->book_valid = 0;
    dut->eval(); // settle w no inputs (dont advance clock - timing bug)
    bool fired = (dut->order_fire != 0); // order_fire is HI
    
    tick(dut); // let pulse clear
    return fired;
}

// with nothing preloaded/armed, the module shouldn't do anything despite market
static void test_reset_silent(){
    std::printf("TEST1: unarmed never fires\n");
    Vtrade_signal *dut = fresh_dut();

    check(dut->order_fire, 0, "no fire post-reset");
    check(dut->fire_count, 0, "fire_count init at 0");
    preload(dut, false, true, 1230500, 100, 1000, 50);
    check(market_update(dut, 1230000, 5000, 1230500, 500), false, "no fire if unarmed");

    dut->final();
    delete dut;
}

// software preloads a buy, market hits that price, order fires with the preloaded values
static void test_buy_fires_at_price(){
    std::printf("TEST2: preloaded buy fires when there's an ask at our trigger\n");
    Vtrade_signal *dut = fresh_dut();
    
    preload(dut, true, true, 1230500, 100, 1000, 50);
    check(market_update(dut, 1230000, 5000, 1231000, 500), false, "ask > trigger");
    check(dut->fire_count, 0, "no fire");
    check(market_update(dut, 1230000, 5000, 1230500, 500), true, "ask <= trigger, fire");
    check(dut->fire_count, 1, "fire_count++");
    check(dut->order_side, 1, "order_side = buy");
    check(dut->order_price, 1230500, "order_price = our limit");
    check(dut->order_shares, 100, "order_shares = preloaded size");

    dut->final();
    delete dut;
}

// software preloads a sell, market hits that price, order fires with preloaded values
static void test_sell_fires_at_price(){
    std::printf("TEST3: preloaded sell fires when there's an ask at our trigger\n");
    Vtrade_signal *dut = fresh_dut();
    
    preload(dut, true, false, 1230000, 200, 1000, 50);
    check(market_update(dut, 1229500, 5000, 1230500, 500), false, "bid < limit");
    check(market_update(dut, 1230000, 5000, 1230500, 500), true, "bid = limit, fire");
    check(dut->order_side, 0, "order_side = sell");
    check(dut->order_shares, 200, "order_shares = preloaded size");

    dut->final();
    delete dut;
}

// if market is better than our limit we'll fire but KEEP OUR PRICE
static void test_better_price_uses_our_limit(){
    std::printf("TEST4: market better than our limit will still use our price\n");
    Vtrade_signal *dut = fresh_dut();

    preload(dut, true, true, 1230500, 100, 1000, 50);
    check(market_update(dut, 1230000, 5000, 1230100, 500), true, "better ask, fires");
    check(dut->order_price, 1230500, "order uses our limit, not market's");

    dut->final();
    delete dut;
}

// do not fire when there isn't enough shares to fill us
static void test_size_requirement(){
    std::printf("TEST5: don't fire if there is insufficient size\n");
    Vtrade_signal *dut = fresh_dut();

    preload(dut, true, true, 1230500, 100, 1000, 100);
    check(market_update(dut, 1230000, 5000, 1230500, 5), false, "5 shares offered");
    check(dut->fire_count, 0, "no fire (5<100 shares needed)");
    check(market_update(dut, 1230000, 5000, 1230500, 100), true, "enough shares, fire");
    
    dut->final();
    delete dut;
}

// if there's a wide spread then some pre-trade risk gate
static void test_spread_requirement(){
    std::printf("TEST6: don't fire if wide spread\n");
    Vtrade_signal *dut = fresh_dut();

    preload(dut, true, true, 1230500, 100, 200, 50);

    check(market_update(dut, 1220000, 5000, 1230500, 500), false, "spread too big");
    check(market_update(dut, 1230400, 5000, 1230500, 500), true, "small spread, fire");

    dut->final();
    delete(dut);
}

// unarm should stop trading in the cycle even if mid-stream
// halted symbol = hard no, same as the kill switch, no matter how good the market looks
static void test_halt_blocks_fire(){
    std::printf("TEST11: a halted symbol never fires\n");
    Vtrade_signal *dut = fresh_dut();

    preload(dut, true, true, 1230500, 100, 1000, 50);
    dut->symbol_trading = 0;
    check(market_update(dut, 1230000, 5000, 1230500, 500), false, "halted blocks fire");
    check(dut->fire_count, 0, "fire_count unchanged");

    dut->symbol_trading = 1;
    check(market_update(dut, 1230000, 5000, 1230500, 500), true, "trading again, fires");
    check(dut->fire_count, 1, "fire_count=1");

    dut->final();
    delete dut;
}

static void test_kill_switch(){
    std::printf("TEST7: unarm stops trade immediately\n");
    Vtrade_signal *dut = fresh_dut();

    preload(dut, true, true, 1230500, 100, 1000, 50);
    check(market_update(dut, 1230000, 5000, 1230500, 500), true, "armed, fires");
    check(dut->fire_count, 1, "fire_count=1");
    dut->cfg_armed = 0;
    check(market_update(dut, 1230000, 5000, 1230500, 500), false, "unarmed blocks fire");
    check(dut->fire_count, 1, "fire_count unchanged");
    dut->cfg_armed = 1;
    check(market_update(dut, 1230000, 5000, 1230500, 500), true, "re-armed, fires");
    check(dut->fire_count, 2, "fire_count++");

    dut->final();
    delete dut;
}

// empty book should have baseline values for bid/ask, and comparing against means market doesn't exist
static void test_empty_market_never_fires(){
    std::printf("TEST8: empty market should not fire\n");
    Vtrade_signal *dut = fresh_dut();

    preload(dut, true, true, 0xFFFFFFFF, 100, 0xFFFFFFFF, 0);
    check(market_update(dut, 1230000, 5000, ASK_EMPTY, 0), false, "no ask side");
    check(market_update(dut, BID_EMPTY, 0, 1230500, 500), false, "no bid side");
    check(market_update(dut, BID_EMPTY, 0, ASK_EMPTY, 0), false, "no market");
    check(dut->fire_count, 0, "no fires on empty book");

    dut->final();
    delete dut;
}

// 1 order per market event (purpose of book_valid tested here)
static void test_one_fire_per_update(){
    std::printf("TEST9: 1 fire per book update NOT 1 per cycle (this happens if book_valid broken)\n");
    Vtrade_signal *dut = fresh_dut();

    preload(dut, true, true, 1230500, 100, 1000, 50);
    dut->best_bid_price = 1230000;
    dut->best_ask_price = 1230500;
    dut->best_bid_shares = 5000;
    dut->best_ask_shares = 500;
    dut->book_valid = 0;

    for (int i = 0; i < 20; i++){
        tick(dut);
        if (dut->order_fire){
            std::printf("FAILED: fired even though no book update\n");
            failures++;
            break;
        }
    }
    check(dut->fire_count, 0, "no fires with no update (even though conditions hold)");

    dut->book_valid = 1;
    tick(dut);
    dut->book_valid = 0;
    for (int i = 0; i < 10; i++){
        tick(dut); // settle
    }
    check(dut->fire_count, 1, "1 fire per 1 update");

    dut->final();
    delete dut;
}

// spread should be computed in the RTL and observable for the software
static void test_spread_readable(){
    std::printf("TEST10: spread is computed and available\n");
    Vtrade_signal *dut = fresh_dut();

    preload(dut, false, true, 0, 0, 0, 0);
    dut->best_bid_price = 1230000;
    dut->best_ask_price = 1230500;
    dut->eval();
    check(dut->spread, 500, "spread = ask - bid");
    dut->best_ask_price = ASK_EMPTY;
    dut->eval();
    check(dut->spread, 0xFFFFFFFF, "max spread if no market");
    
    dut->final();
    delete dut;
}


// a book that lost an order can show a top that isn't on the exchange anymore, so it's a hard no like a halt
static void test_book_not_ok_blocks_fire(){
    std::printf("TEST12: a book that lost an order never fires\n");
    Vtrade_signal *dut = fresh_dut();

    preload(dut, true, true, 1230500, 100, 1000, 50);
    dut->book_ok = 0;
    check(market_update(dut, 1230000, 5000, 1230500, 500), false, "book not ok blocks fire");
    check(dut->fire_count, 0, "fire_count unchanged");

    dut->final();
    delete dut;
}

// the CSR disarms on a fire, but that lands the cycle after, so a 2nd update right behind the fire can't sneak out
static void test_no_back_to_back_fire(){
    std::printf("TEST13: 2 book updates in a row while armed is held only fire once\n");
    Vtrade_signal *dut = fresh_dut();

    preload(dut, true, true, 1230500, 100, 1000, 50);
    dut->best_bid_price = 1230000;
    dut->best_ask_price = 1230500;
    dut->best_bid_shares = 5000;
    dut->best_ask_shares = 500;

    int fires = 0;
    dut->book_valid = 1;
    tick(dut);
    fires += dut->order_fire;
    tick(dut);
    fires += dut->order_fire;
    dut->book_valid = 0;
    tick(dut);
    fires += dut->order_fire;
    check(fires, 1, "1 fire for 2 back to back updates");
    check(dut->fire_count, 1, "fire_count = 1");

    dut->final();
    delete dut;
}

// the bid can't be at or above the ask in a real book, so if it is, the book is wrong somewhere
static void test_crossed_book_never_fires(){
    std::printf("TEST14: a crossed or locked book never fires, even with no spread limit\n");
    Vtrade_signal *dut = fresh_dut();

    preload(dut, true, true, 1230500, 100, 0xFFFFFFFF, 50); // spread limit off
    dut->best_bid_price = 1230600;
    dut->best_ask_price = 1230500;
    dut->best_bid_shares = 5000;
    dut->best_ask_shares = 500;
    for (int locked = 0; locked < 2; locked++){
        if (locked) dut->best_bid_price = 1230500;
        dut->book_valid = 1;
        tick(dut);
        check(dut->order_fire, 0, locked ? "locked" : "crossed");
        dut->book_valid = 0;
        tick(dut);
    }

    dut->final();
    delete dut;
}

// the size is 0 after a reset, so arming without setting it would send an order for nothing
static void test_zero_shares_never_fires(){
    std::printf("TEST15: an order for 0 shares never fires\n");
    for (bool buy : {true, false}){
        Vtrade_signal *dut = fresh_dut();
        preload(dut, true, buy, buy ? 1230500 : 1230000, 0, 1000, 50);
        check(market_update(dut, 1230000, 500, 1230500, 500), false, "0 shares, no fire");
        check(dut->fire_count, 0, "and nothing counted");
        dut->cfg_order_shares = 1;
        check(market_update(dut, 1230000, 500, 1230500, 500), true, "1 share is a real order");
        dut->final();
        delete dut;
    }
}

// written from the rules and not from the RTL, so the 2 can't share a bug
// every reason not to fire is its own bit
enum Reason {
    DISARMED, HALTED, BOOK_NOT_OK, NO_BID, NO_ASK, CROSSED, PRICE, SIZE, SPREAD, NO_SHARES, JUST_FIRED, NUM_REASONS
};
static const char *REASON_NAMES[NUM_REASONS] = {
    "disarmed", "halted", "book not ok", "no bid", "no ask", "crossed or locked", "price", "size", "spread", "0 shares", "fired last cycle"
};

static uint32_t reasons_not_to_fire(const Vtrade_signal *dut, bool just_fired){
    int64_t bid = dut->best_bid_price; // 64b, so nothing in here can wrap
    int64_t ask = dut->best_ask_price;
    bool buy = dut->cfg_side;
    bool no[NUM_REASONS] = {};
    no[DISARMED] = !dut->cfg_armed;
    no[HALTED] = !dut->symbol_trading;
    no[BOOK_NOT_OK] = !dut->book_ok;
    no[NO_BID] = bid == BID_EMPTY;
    no[NO_ASK] = ask == ASK_EMPTY;
    no[CROSSED] = bid >= ask;
    no[PRICE] = buy ? ask > (int64_t)dut->cfg_trigger_price : bid < (int64_t)dut->cfg_trigger_price;
    no[SIZE] = (buy ? dut->best_ask_shares : dut->best_bid_shares) < dut->cfg_size_min;
    no[SPREAD] = ask - bid > (int64_t)dut->cfg_spread_max;
    no[NO_SHARES] = dut->cfg_order_shares == 0;
    no[JUST_FIRED] = just_fired;
    uint32_t bits = 0;
    for (int i = 0; i < NUM_REASONS; i++){
        bits |= (uint32_t)no[i] << i;
    }
    return bits;
}

static void test_random_against_rules(uint32_t seed){
    std::printf("TEST16: random markets and settings against the rules, seed %u\n", seed);
    Vtrade_signal *dut = fresh_dut();
    std::mt19937 rng(seed);
    auto one_in = [&](uint32_t n){ return rng() % n == 0; };
    // close together, so every comparison lands on both sides and right on the edge. sometimes the far ends of 32b
    auto near = [&](uint32_t base){ return one_in(30) ? (one_in(2) ? 0u : 0xFFFFFFFFu) : base + rng() % 8; };

    int failures_before = failures;
    bool just_fired = false;
    uint32_t fires = 0;
    uint32_t alone[NUM_REASONS] = {}; // times it was the only reason not to fire
    uint32_t buys = 0, sells = 0, price_edge = 0, size_edge = 0, spread_edge = 0, better = 0, resets = 0, no_update = 0;

    static constexpr int CYCLES = 200000;
    for (int cycle = 0; cycle < CYCLES && failures - failures_before < 5; cycle++){
        dut->clk = 0;
        dut->rst_n = !one_in(2000);
        dut->book_valid = !one_in(4);
        dut->cfg_armed = !one_in(8);
        dut->symbol_trading = !one_in(8);
        dut->book_ok = !one_in(8);
        dut->cfg_side = one_in(2);
        dut->best_bid_price = near(1000);
        dut->best_ask_price = near(1005);
        dut->cfg_trigger_price = near(1003);
        dut->best_bid_shares = near(100);
        dut->best_ask_shares = near(100);
        dut->cfg_size_min = near(98);
        dut->cfg_spread_max = near(4);
        if (one_in(10)){ // a real wide market, so every bit of the spread matters
            dut->best_ask_price = dut->best_bid_price + (rng() >> rng() % 32);
            dut->cfg_trigger_price = dut->cfg_side ? 0xFFFFFFFE : 1;
            dut->cfg_spread_max = one_in(2) ? dut->best_ask_price - dut->best_bid_price + rng() % 3 - 1 : rng() >> rng() % 32;
        }
        dut->cfg_order_shares = one_in(8) ? 0 : rng();
        dut->msg_ingress_cycle = rng();
        dut->msg_packet_cycle = rng();
        dut->eval();

        uint32_t why_not = reasons_not_to_fire(dut, just_fired);
        bool fire = dut->rst_n && dut->book_valid && why_not == 0;
        bool market = !(why_not & (1u << NO_BID | 1u << NO_ASK | 1u << CROSSED));
        check(dut->spread, market ? dut->best_ask_price - dut->best_bid_price : 0xFFFFFFFF, "spread");
        if (dut->rst_n && dut->book_valid){
            for (int i = 0; i < NUM_REASONS; i++){
                alone[i] += why_not == 1u << i;
            }
        }
        no_update += dut->rst_n && !dut->book_valid && why_not == 0;
        if (fire){
            uint32_t price = dut->cfg_side ? dut->best_ask_price : dut->best_bid_price;
            uint32_t size = dut->cfg_side ? dut->best_ask_shares : dut->best_bid_shares;
            (dut->cfg_side ? buys : sells)++;
            price_edge += price == dut->cfg_trigger_price;
            better += price != dut->cfg_trigger_price;
            size_edge += size == dut->cfg_size_min;
            spread_edge += dut->best_ask_price - dut->best_bid_price == dut->cfg_spread_max;
        }

        dut->clk = 1;
        dut->eval();
        fires = !dut->rst_n ? 0 : fires + fire;
        resets += !dut->rst_n;
        check(dut->order_fire, fire, "fires exactly when it should");
        check(dut->fire_count, fires, "fire count");
        if (fire){
            check(dut->order_side, dut->cfg_side, "order side");
            check(dut->order_price, dut->cfg_trigger_price, "order price is our trigger");
            check(dut->order_shares, dut->cfg_order_shares, "order size");
            check(dut->order_ingress_cycle, dut->msg_ingress_cycle, "stamp of the msg that fired");
            check(dut->order_packet_cycle, dut->msg_packet_cycle, "stamp of its packet");
        }
        just_fired = fire;
        if (failures != failures_before){
            std::printf("    seed %u, cycle %d\n", seed, cycle);
        }
    }

    // 0 of any of these means it never got tested
    auto seen = [&](const std::string &what, uint32_t count){
        if (seed == 1){
            std::printf("    %-34s %u\n", what.c_str(), count);
        }
        check(count > 0, 1, what.c_str());
    };
    for (int i = 0; i < NUM_REASONS; i++){
        if (i == NO_ASK){
            continue; // no ask is price 0xFFFFFFFF, so the price or spread nearly always says no too. TEST8 has it
        }
        seen(std::string("only reason: ") + REASON_NAMES[i], alone[i]);
    }
    seen("would've fired, but no update", no_update);
    seen("buys", buys);
    seen("sells", sells);
    seen("price right at the trigger", price_edge);
    seen("price better than the trigger", better);
    seen("size right at the min", size_edge);
    seen("spread right at the max", spread_edge);
    seen("resets", resets);

    dut->final();
    delete dut;
}

int main(int argc, char **argv){
    Verilated::commandArgs(argc, argv);

    test_reset_silent();
    test_buy_fires_at_price();
    test_sell_fires_at_price();
    test_better_price_uses_our_limit();
    test_size_requirement();
    test_spread_requirement();
    test_kill_switch();
    test_empty_market_never_fires();
    test_one_fire_per_update();
    test_spread_readable();
    test_halt_blocks_fire();
    test_book_not_ok_blocks_fire();
    test_no_back_to_back_fire();
    test_crossed_book_never_fires();
    test_zero_shares_never_fires();
    for (uint32_t seed = 1; seed <= 5; seed++){
        test_random_against_rules(seed);
    }

    std::printf("\n%s (Failures: %d)\n",
                failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}