/*
rm -rf obj_dir
verilator --cc --exe --build -j 0 --assert +define+SIM --top-module risk_gate rtl/risk_gate.sv tb/tb_risk_gate.cpp
./obj_dir/Vrisk_gate
*/

#include "Vrisk_gate.h"
#include <verilated.h>
#include <cstdio>
#include <cstdint>
#include <random>
#include <string>
#include <vector>
#include "contracts.hpp"

static int failures = 0;
static constexpr uint32_t ASK_EMPTY = 0xFFFFFFFF;
static constexpr uint32_t BID_EMPTY = 0;

// block_reason bits
enum Reason {
    DISARMED, HALTED, SIZE, PRICE, POSITION, GAP, WINDOW, LOADING, NUM_REASONS
};

static void check(uint64_t got, uint64_t expected, const char *what){
    if (got != expected){
        std::printf("FAIL %-40s got: 0x%llx, expected: 0x%llx\n", what, (unsigned long long)got, (unsigned long long)expected);
        failures++;
    }
}

static void tick(Vrisk_gate *dut){
    REQUIRES(dut != nullptr);
    //

    dut->clk = 0;
    dut->eval();
    dut->clk = 1;
    dut->eval();
}

struct Limits {
    int32_t position = 0;
    uint32_t max_position = 1000;
    uint32_t max_shares = 500;
    uint32_t price_band = 100;
    uint32_t min_gap = 0;
    uint32_t max_orders = 1000;
    uint32_t window = 0;
};

// what top_csr does on a commit
static void load(Vrisk_gate *dut, const Limits &lim, bool new_position){
    dut->cfg_position = (uint32_t)lim.position;
    dut->cfg_max_position = lim.max_position;
    dut->cfg_max_shares = lim.max_shares;
    dut->cfg_price_band = lim.price_band;
    dut->cfg_min_gap = lim.min_gap;
    dut->cfg_max_orders = lim.max_orders;
    dut->cfg_window = lim.window;
    dut->cfg_load = 1;
    dut->cfg_new_position = new_position;
    tick(dut);
    dut->cfg_load = 0;
    dut->cfg_new_position = 0;
    tick(dut);
}

static Vrisk_gate *fresh_dut(){
    Vrisk_gate *dut = new Vrisk_gate;
    dut->rst_n = 0;
    dut->in_fire = 0;
    dut->best_bid_price = 1230000;
    dut->best_ask_price = 1230500;
    dut->symbol_trading = 1;
    dut->book_ok = 1;
    dut->cfg_armed = 1;
    for (int i = 0; i < 5; i++){
        tick(dut);
    }
    dut->rst_n = 1;
    tick(dut);
    return dut;
}

// 1 order for 1 cycle, true if it got out in that same cycle
static bool send(Vrisk_gate *dut, bool buy, uint32_t price, uint32_t shares){
    dut->in_fire = 1;
    dut->in_side = buy;
    dut->in_price = price;
    dut->in_shares = shares;
    dut->clk = 0;
    dut->eval();
    bool out = dut->out_fire;
    check(out != dut->blocked, 1, "sent or blocked, exactly 1 of them");
    if (out){
        check(dut->out_side, buy, "side unchanged");
        check(dut->out_price, price, "price unchanged");
        check(dut->out_shares, shares, "shares unchanged");
    }
    tick(dut);
    dut->in_fire = 0;
    return out;
}

static void test_reset_blocks_everything(){
    std::printf("TEST1: nothing gets out until the limits are set\n");
    Vrisk_gate *dut = fresh_dut();
    check(send(dut, true, 1230500, 1), 0, "blocked");
    check(dut->block_reason, 1 << SIZE | 1 << POSITION | 1 << WINDOW, "size, position and order count all said no");
    load(dut, Limits(), true);
    check(send(dut, true, 1230500, 1), 1, "sent once they're set");
    dut->final();
    delete dut;
}

static void test_each_limit(){
    std::printf("TEST2: each limit, right at it and 1 past it\n");
    Vrisk_gate *dut = fresh_dut();
    Limits lim;
    load(dut, lim, true);

    check(send(dut, true, 1230500, 500), 1, "500 shares is the max");
    check(send(dut, true, 1230500, 501), 0, "501 isn't ok");
    check(dut->block_reason, 1 << SIZE | 1 << POSITION, "too big, and 1 share over the position too");
    check(send(dut, true, 1230500, 0), 0, "0 shares isn't an order");

    check(send(dut, true, 1230600, 1), 1, "buying 100 over the ask");
    check(send(dut, true, 1230601, 1), 0, "101 over");
    check(dut->block_reason, 1 << PRICE, "price");
    check(send(dut, false, 1229900, 1), 1, "selling 100 under the bid");
    check(send(dut, false, 1229899, 1), 0, "101 under");
    check(send(dut, true, 1, 1), 1, "a buy way under the market can't overpay");
    check(send(dut, false, 0xFFFFFFFF, 1), 1, "or a sell way over it");

    // 502 bought so far, so 498 left
    check(send(dut, true, 1230500, 499), 0, "1 share over the position limit");
    check(dut->block_reason, 1 << POSITION, "position");
    check(send(dut, true, 1230500, 498), 1, "exactly at it");
    check(send(dut, true, 1230500, 1), 0, "full");
    check(dut->sent_buys, 1000, "sent buys");
    check(dut->sent_sells, 2, "sent sells");

    check(dut->sent_count, 6, "orders sent");
    check(dut->blocked_count, 6, "orders blocked");
    dut->final();
    delete dut;
}

// both orders could be sitting at the exchange, and only 1 of them might fill
static void test_a_sell_doesnt_make_room_to_buy(){
    std::printf("TEST3: a sell doesn't make room for a buy until software says it filled\n");
    Vrisk_gate *dut = fresh_dut();
    Limits lim;
    load(dut, lim, true);
    send(dut, true, 1230500, 500);
    send(dut, true, 1230500, 500);
    check(send(dut, false, 1230000, 500), 1, "sell 500");
    check(send(dut, true, 1230500, 100), 0, "if that never fills we'd be at 1100");

    // everything filled, so we really have 500
    lim.position = 500;
    load(dut, lim, true);
    check(send(dut, true, 1230500, 500), 1, "now there's room for 500");
    check(send(dut, true, 1230500, 1), 0, "and no more");

    // short: -900, so 100 left to sell and 1900 to buy
    lim.position = -900;
    lim.max_shares = 5000;
    load(dut, lim, true);
    check(send(dut, false, 1230000, 101), 0, "past 1000 short");
    check(send(dut, false, 1230000, 100), 1, "exactly 1000 short");
    check(send(dut, true, 1230500, 1901), 0, "past 1000 long");
    check(send(dut, true, 1230500, 1900), 1, "exactly 1000 long");
    dut->final();
    delete dut;
}

static void test_new_settings_dont_forget(){
    std::printf("TEST4: new settings don't forget what was already sent\n");
    Vrisk_gate *dut = fresh_dut();
    Limits lim;
    lim.max_orders = 3;
    load(dut, lim, true);
    send(dut, true, 1230500, 500);
    send(dut, true, 1230500, 400);
    load(dut, lim, false); // settings changed, but software didn't say what filled
    check(send(dut, true, 1230500, 101), 0, "still only 100 left");
    check(send(dut, true, 1230500, 100), 1, "100 is ok");
    lim.max_position = 5000;
    load(dut, lim, true);
    check(send(dut, true, 1230500, 1), 0, "that was the 3rd order, and a load doesn't start the window over");
    check(dut->block_reason, 1 << WINDOW, "too many orders");
    // lowering the limit under what we have can't wrap into a huge one
    lim.max_orders = 100;
    lim.max_position = 10;
    lim.position = 500;
    load(dut, lim, true);
    check(send(dut, true, 1230500, 1), 0, "already over, so no buys");
    check(send(dut, false, 1230000, 500), 1, "selling is how we get back under");
    dut->final();
    delete dut;
}

static void test_rate(){
    std::printf("TEST5: min gap and orders per window\n");
    Vrisk_gate *dut = fresh_dut();
    Limits lim;
    lim.min_gap = 10;
    load(dut, lim, true);
    check(send(dut, true, 1230500, 1), 1, "first");
    for (int i = 0; i < 8; i++){
        tick(dut);
    }
    check(send(dut, true, 1230500, 1), 0, "9 cycles later is too soon");
    check(dut->block_reason, 1 << GAP, "gap");
    check(send(dut, true, 1230500, 1), 1, "10 is ok");

    lim.min_gap = 0;
    lim.window = 100;
    lim.max_orders = 2;
    load(dut, lim, true);
    for (int i = 0; i < 100; i++){
        tick(dut); // whatever window we're in ends
    }
    int sent = 0;
    for (int i = 0; i < 1000; i++){
        sent += send(dut, true, 1230500, 1);
    }
    check(sent, 22, "1000 cycles that start partway into a window touch 11 of them, 2 orders each");
    dut->final();
    delete dut;
}

static void test_no_market(){
    std::printf("TEST6: nothing goes out without a real market\n");
    struct Case { uint32_t bid, ask; bool trading, ok, armed; uint32_t reason; const char *what; };
    for (const Case &c : {
        Case{BID_EMPTY, 1230500, true, true, true, 1 << HALTED, "no bids"},
        Case{1230000, ASK_EMPTY, true, true, true, 1 << HALTED, "no asks"},
        Case{1230500, 1230500, true, true, true, 1 << HALTED, "locked"},
        Case{1230000, 1230500, false, true, true, 1 << HALTED, "halted"},
        Case{1230000, 1230500, true, false, true, 1 << HALTED, "bad book"},
        Case{1230000, 1230500, true, true, false, 1 << DISARMED, "disarmed on the way out"}
    }){
        Vrisk_gate *dut = fresh_dut();
        load(dut, Limits(), true);
        dut->best_bid_price = c.bid;
        dut->best_ask_price = c.ask;
        tick(dut);
        dut->symbol_trading = c.trading;
        dut->book_ok = c.ok;
        dut->cfg_armed = c.armed;
        check(send(dut, true, 1230000, 1), 0, c.what);
        check(dut->block_reason, c.reason, c.what);
        dut->final();
        delete dut;
    }
}

// the same rules written a different way: it keeps every order it let out and adds them up each time
struct Sent {
    uint64_t cycle;
    bool buy;
    uint32_t shares;
};

static void test_random_against_rules(uint32_t seed){
    std::printf("TEST7: random orders and limits against the rules, seed %u\n", seed);
    Vrisk_gate *dut = fresh_dut();
    std::mt19937 rng(seed);
    auto one_in = [&](uint32_t n){ return rng() % n == 0; };
    auto far_end = [&](uint32_t normal){ return one_in(40) ? (one_in(2) ? 0u : 0xFFFFFFFFu) : normal; };

    int failures_before = failures;
    Limits lim; // in use
    lim.max_position = lim.max_shares = lim.price_band = lim.max_orders = 0;
    std::vector<Sent> sent; // since the position was last set
    uint64_t last_cycle = 0; // of the last order, from any time
    bool any = false;
    uint64_t window_start = 0;
    uint32_t in_window = 0;
    uint32_t sent_count = 0, blocked_count = 0;
    uint32_t last_bid = 1230000, last_ask = 1230500; // the market a cycle ago
    uint32_t last_band = 0;
    int loading = 0;
    uint32_t alone[NUM_REASONS] = {};
    uint32_t at_position = 0, at_size = 0, at_price = 0, at_gap = 0, sent_after_load = 0, back_to_back = 0, resets = 0;
    bool after_reset = false;

    static constexpr int CYCLES = 200000;
    for (uint64_t now = 1; now <= CYCLES && failures - failures_before < 5; now++){
        dut->clk = 0;
        dut->rst_n = !one_in(3000);
        dut->cfg_load = 0;
        dut->cfg_new_position = 0;
        if (one_in(60)){
            lim.position = (int32_t)far_end(rng() % 41 - 20);
            if (one_in(100)){
                lim.position = INT32_MIN;
            }
            lim.max_position = far_end(rng() % 60);
            lim.max_shares = far_end(rng() % 12);
            lim.price_band = far_end(rng() % 8);
            lim.min_gap = far_end(one_in(2) ? 0 : rng() % 6);
            lim.max_orders = far_end(rng() % 12);
            lim.window = one_in(3) ? 0 : 1 + rng() % 30;
            dut->cfg_load = 1;
            dut->cfg_new_position = !one_in(3);
            loading = 2;
        }
        dut->cfg_position = (uint32_t)lim.position;
        dut->cfg_max_position = lim.max_position;
        dut->cfg_max_shares = lim.max_shares;
        dut->cfg_price_band = lim.price_band;
        dut->cfg_min_gap = lim.min_gap;
        dut->cfg_max_orders = lim.max_orders;
        dut->cfg_window = lim.window;
        dut->cfg_armed = !one_in(20);
        dut->symbol_trading = !one_in(30);
        dut->book_ok = !one_in(30);
        dut->in_fire = one_in(2);
        dut->in_side = one_in(2);
        dut->in_price = far_end(1000 + rng() % 24 - 8);
        dut->in_shares = far_end(rng() % 10);
        uint32_t bid = far_end(1000 + rng() % 4);
        uint32_t ask = far_end(1003 + rng() % 5);
        dut->best_bid_price = bid;
        dut->best_ask_price = ask;
        dut->eval();

        // what the rules say, all in 64b so nothing wraps
        int64_t shares = dut->in_shares;
        int64_t price = dut->in_price;
        int64_t bought = 0, sold = 0;
        for (const Sent &o : sent){
            (o.buy ? bought : sold) += o.shares;
        }
        int64_t worst = dut->in_side ? (int64_t)lim.position + bought + shares : -(int64_t)lim.position + sold + shares;
        int64_t limit_price = dut->in_side ? (int64_t)last_ask + last_band : (int64_t)last_bid - last_band;
        bool no[NUM_REASONS] = {};
        no[DISARMED] = !dut->cfg_armed;
        no[HALTED] = !dut->symbol_trading || !dut->book_ok || last_bid == BID_EMPTY || last_ask == ASK_EMPTY || last_bid >= last_ask;
        no[SIZE] = shares == 0 || shares > (int64_t)lim.max_shares;
        no[PRICE] = dut->in_side ? price > limit_price : price < limit_price;
        no[POSITION] = worst > (int64_t)lim.max_position;
        no[GAP] = any && now - last_cycle < lim.min_gap;
        no[WINDOW] = in_window >= lim.max_orders;
        no[LOADING] = loading > 0;
        uint32_t why = 0;
        for (int i = 0; i < NUM_REASONS; i++){
            why |= (uint32_t)no[i] << i;
        }
        // while it's loading the room isn't ready yet, and it's blocked either way
        uint32_t known = no[LOADING] ? ~(1u << POSITION) : ~0u;
        // and right after a reset it hasn't seen a market, so there's no price to be far from
        known &= after_reset ? ~(1u << PRICE) : ~0u;
        int failures_this_cycle = failures;
        bool out = dut->in_fire && why == 0;

        check(dut->out_fire, out, "sent exactly when it should be");
        check(dut->blocked, dut->in_fire && !out, "blocked exactly when it should be");
        check(dut->out_price, dut->in_price, "price unchanged");
        check(dut->out_shares, dut->in_shares, "shares unchanged");
        check(dut->out_side, dut->in_side, "side unchanged");
        if (dut->rst_n && dut->in_fire){
            for (int i = 0; i < NUM_REASONS; i++){
                alone[i] += (why & known) == 1u << i;
            }
        }
        if (dut->rst_n && out){
            at_position += worst == (int64_t)lim.max_position;
            at_size += shares == (int64_t)lim.max_shares;
            at_price += price == limit_price;
            at_gap += lim.min_gap > 1 && any && now - last_cycle == lim.min_gap;
            back_to_back += any && now - last_cycle == 1;
            sent_after_load += loading == 0 && !sent.empty();
        }

        bool blocked = dut->in_fire && !out;
        dut->clk = 1;
        dut->eval();

        if (!dut->rst_n){
            // software's settings go to 0 too
            lim = Limits();
            lim.max_position = lim.max_shares = lim.price_band = lim.max_orders = 0;
            sent.clear();
            any = false;
            window_start = now + 1;
            in_window = 0;
            sent_count = blocked_count = 0;
            loading = 0;
            resets++;
            last_bid = BID_EMPTY; // no market until it's seen one
            last_ask = ASK_EMPTY;
            last_band = 0;
            after_reset = true;
        }
        else {
            if (dut->cfg_load && dut->cfg_new_position){
                sent.clear();
            }
            if (out){
                sent.push_back({now, (bool)dut->in_side, dut->in_shares});
                last_cycle = now;
                any = true;
                sent_count++;
                in_window++;
            }
            if (blocked){
                blocked_count++;
                check(dut->block_reason & known, why & known, "says every reason");
            }
            // a window is that many cycles long, and the next one starts right after it
            if (lim.window != 0 && now + 1 - window_start >= lim.window){
                window_start = now + 1;
                in_window = 0;
            }
            after_reset = false;
            last_bid = bid;
            last_ask = ask;
            last_band = lim.price_band;
            loading -= loading > 0;
        }
        bought = sold = 0;
        for (const Sent &o : sent){
            (o.buy ? bought : sold) += o.shares;
        }
        check(dut->sent_buys, bought, "sent buys");
        check(dut->sent_sells, sold, "sent sells");
        check(dut->sent_count, sent_count, "sent count");
        check(dut->blocked_count, blocked_count, "blocked count");
        if (failures != failures_this_cycle){
            std::printf("    seed %u, cycle %llu, why 0x%x, reason 0x%x\n", seed, (unsigned long long)now, why, dut->block_reason);
        }
    }

    static const char *NAMES[NUM_REASONS] = {"disarmed", "halted or bad market", "size", "price", "position", "gap", "window", "settings loading"};
    auto seen = [&](const std::string &what, uint32_t count){
        if (seed == 1){
            std::printf("    %-34s %u\n", what.c_str(), count);
        }
        check(count > 0, 1, what.c_str());
    };
    for (int i = 0; i < NUM_REASONS; i++){
        seen(std::string("only reason: ") + NAMES[i], alone[i]);
    }
    seen("right at the position limit", at_position);
    seen("right at the max size", at_size);
    seen("right at the price band", at_price);
    seen("right at the min gap", at_gap);
    seen("2 orders in a row", back_to_back);
    seen("sent with others still out", sent_after_load);
    seen("resets", resets);

    dut->final();
    delete dut;
}

int main(int argc, char **argv){
    Verilated::commandArgs(argc, argv);

    test_reset_blocks_everything();
    test_each_limit();
    test_a_sell_doesnt_make_room_to_buy();
    test_new_settings_dont_forget();
    test_rate();
    test_no_market();
    for (uint32_t seed = 1; seed <= 5; seed++){
        test_random_against_rules(seed);
    }

    std::printf("\n%s (Failures: %d)\n", failures == 0 ? "PASSED" : "FAILED", failures);
    return failures == 0 ? 0 : 1;
}
