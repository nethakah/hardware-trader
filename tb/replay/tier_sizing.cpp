// sizes a multi-symbol tiered book against a real day
// tiered = only the best N levels per side of the S busiest symbols live on chip, everything deeper lives in DRAM
// for every (S, N, k) it measures:
// - on-chip orders at the worst moment of the day (1 pool shared by every symbol, and 1 partition per symbol)
// - on-chip Mb for those orders plus the level slots
// - fast path %: book messages that only touch levels already on chip
// - orders moved between chip and DRAM (a level gets pushed out past the edge, or pulled back up when the chip runs short)
// - DRAM accesses in the busiest millisecond (slow path messages + moved orders)
// k is hysteresis: up to N+k levels stay on chip, so a level near the edge doesn't bounce to DRAM and back on every tick
// this is the table for the quants: they say which S and N the strategy needs, this says what it costs
/*
clang++ -std=c++17 -O2 -Wall -Wextra -o tb/replay/tier_sizing tb/replay/tier_sizing.cpp tb/replay/itch_file_reader.cpp -lz
./tb/replay/tier_sizing ~/data/itch/12302019.NASDAQ_ITCH50.gz
--check reruns every window with a plain list of held prices after every op and compares (slow, for small files)
*/

#include "itch_file_reader.hpp"
#include "itch_to_model.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <vector>

static constexpr size_t NUM_LOCATES = 1 << 16; // stock_locate is 16b

// N: levels per side on chip
static constexpr size_t N_TIERS[] = {1, 5, 10, 25, 50, 100};
static constexpr size_t NUM_N = sizeof(N_TIERS) / sizeof(N_TIERS[0]);
static constexpr size_t NMAX = 100;

// k: spare level slots past N, so up to N+k levels stay on chip before the deepest one gets evicted
static constexpr size_t K_TIERS[] = {0, 1, 2, 5};
static constexpr size_t NUM_K = sizeof(K_TIERS) / sizeof(K_TIERS[0]);
static constexpr size_t KMAX = 5;

// 1 config per (N, k), cfg = n*NUM_K + k
static constexpr size_t NUM_CFG = NUM_N * NUM_K;
static constexpr size_t WHOLE_BOOK = NUM_CFG; // extra column: every level on chip (what we'd need without tiering)
static constexpr size_t MAX_HELD = NMAX + KMAX; // most levels any config holds on 1 side, a message past it can't touch any window

// S: symbols on chip, busiest first by book messages (how a strategy would pick its universe)
static constexpr size_t ALL_SYMBOLS = SIZE_MAX;
static constexpr size_t S_TIERS[] = {1, 10, 100, 1000, ALL_SYMBOLS};
static constexpr size_t NUM_S = sizeof(S_TIERS) / sizeof(S_TIERS[0]);

// entry sizes as the RTL has them today (msg_pkg.sv)
// order_entry_t already carries stock_locate, so 1 pool can hold every symbol's orders
static constexpr uint64_t ORDER_BITS = 160; // order_entry_t
static constexpr uint64_t LEVEL_BITS = 96; // level_t
static constexpr double MBIT = 1024.0 * 1024.0; // how Xilinx counts it (xczu7ev: 11 Mb BRAM + 27 Mb URAM)

static constexpr uint64_t NS_PER_MS = 1000000; // ITCH timestamps are ns since midnight

// 1 side's on-chip window, per config
// the chip always holds the best `held` levels, and held stays between N and N+k once the side is deep enough
struct Window{
    size_t held[NUM_CFG] = {};
    int64_t orders[NUM_CFG] = {}; // orders in those levels
    bool full = false; // the side has at least MAX_HELD levels, so boundary is a real price
    uint32_t boundary = 0; // price of the MAX_HELD-th best level
};

struct Symbol{
    BookModel book;
    Window win[2]; // [is_buy]
    int64_t peak[NUM_CFG + 1] = {}; // most orders on chip at once (both sides), last = whole book
    size_t first_tier = 0; // smallest S tier this symbol is in
    std::vector<uint32_t> check_held[2][NUM_CFG]; // --check only: the held prices as a plain list, best first
};

// totals over the S busiest symbols, 1 per S tier
struct Tier{
    uint64_t messages = 0;
    int64_t live[NUM_CFG + 1] = {}; // on-chip orders right now
    int64_t peak[NUM_CFG + 1] = {}; // most at once (1 shared pool)
    uint64_t slow[NUM_CFG] = {}; // book messages that touched a level in DRAM
    uint64_t moved[NUM_CFG] = {}; // orders pulled up from DRAM or pushed out to it
    uint64_t ms_dram[NUM_CFG] = {}; // DRAM accesses so far in the current ms
    uint64_t ms_dram_peak[NUM_CFG] = {};
    int64_t live_levels = 0; // whole book only (a window has fixed slots)
    int64_t peak_levels = 0;
};

// 1 change to 1 side of a book (a U is 2 of these: its delete half, then its add half)
struct Op{
    bool is_buy;
    uint32_t price;
    bool level_created;
    bool level_removed;
    int order_delta; // +1 an order joined the level, -1 one left, 0 it only shrank
};

// what 1 message did to its symbol, summed over its ops
struct MsgEffect{
    int64_t delta[NUM_CFG + 1] = {}; // change in on-chip orders
    uint64_t moved[NUM_CFG] = {};
    bool slow[NUM_CFG] = {}; // some op touched a level that wasn't on chip
    int64_t level_delta = 0;
};

static bool worse(uint32_t a, uint32_t b, bool is_buy){
    return is_buy ? (a < b) : (a > b);
}

// runs after the op is already in the book
static void apply_op(Symbol &sym, const Op &op, MsgEffect &fx){
    Window &w = sym.win[op.is_buy];
    fx.delta[WHOLE_BOOK] += op.order_delta;
    fx.level_delta += (int)op.level_created - (int)op.level_removed;

    // past the MAX_HELD-th level no config holds it and nothing crosses an edge, so skip the walk (most of a deep book's traffic)
    if (w.full && worse(op.price, w.boundary, op.is_buy)){
        for (size_t c = 0; c < NUM_CFG; c++){
            fx.slow[c] = true;
        }
        return;
    }

    // same levels as before: only the order count of a held level changes
    if (!op.level_created && !op.level_removed){
        size_t r = sym.book.rank_of(op.is_buy, op.price, MAX_HELD);
        for (size_t c = 0; c < NUM_CFG; c++){
            if (r < w.held[c]){
                w.orders[c] += op.order_delta;
                fx.delta[c] += op.order_delta;
            }
            else{
                fx.slow[c] = true;
            }
        }
        return;
    }

    // a level came or went: walk MAX_HELD+1 deep so the level just past the deepest window is known too
    uint32_t prices[MAX_HELD + 1];
    uint32_t orders[MAX_HELD + 1];
    int64_t prefix[MAX_HELD + 2]; // prefix[i] = orders in the best i levels
    size_t k = sym.book.top_levels(op.is_buy, MAX_HELD + 1, prices, orders);
    size_t levels = op.is_buy ? sym.book.bid_level_count() : sym.book.ask_level_count();
    prefix[0] = 0;
    for (size_t i = 0; i < k; i++){
        prefix[i + 1] = prefix[i] + orders[i];
    }

    size_t r = 0;
    while (r < k && worse(op.price, prices[r], op.is_buy)){
        r++;
    }

    for (size_t n = 0; n < NUM_N; n++){
        for (size_t kk = 0; kk < NUM_K; kk++){
            size_t c = n * NUM_K + kk;
            size_t N = N_TIERS[n];
            size_t cap = N + K_TIERS[kk];
            size_t &held = w.held[c];

            if (op.level_created){
                // joins the chip if it lands inside what's held, or right behind it while there's a spare slot
                if (r < held || (r == held && held < cap)){
                    held++;
                    // no spare slot left: the deepest held level goes out to DRAM
                    if (held > cap){
                        fx.moved[c] += orders[cap];
                        held = cap;
                    }
                }
                else{
                    fx.slow[c] = true;
                }
            }
            else{
                if (r < held){
                    held--;
                    // only refill once it's under N, that's the hysteresis
                    while (held < N && held < levels){
                        fx.moved[c] += orders[held];
                        held++;
                    }
                }
                else{
                    fx.slow[c] = true;
                }
            }

            fx.delta[c] += prefix[held] - w.orders[c];
            w.orders[c] = prefix[held];
        }
    }

    w.full = (levels >= MAX_HELD);
    if (w.full){
        w.boundary = prices[MAX_HELD - 1];
    }
}

// --check: the same rules again on a plain list of held prices, using the whole book instead of ranks and counters
struct CheckEffect{
    uint64_t moved[NUM_CFG] = {};
    bool slow[NUM_CFG] = {};
};

static void check_op(Symbol &sym, const Op &op, CheckEffect &cx){
    size_t levels = op.is_buy ? sym.book.bid_level_count() : sym.book.ask_level_count();
    std::vector<uint32_t> prices(levels + 1);
    std::vector<uint32_t> orders(levels + 1);
    sym.book.top_levels(op.is_buy, levels, prices.data(), orders.data());
    auto orders_at = [&](uint32_t price) -> int64_t {
        return orders[std::find(prices.begin(), prices.begin() + levels, price) - prices.begin()];
    };
    auto better = [&](uint32_t a, uint32_t b){
        return worse(b, a, op.is_buy);
    };
    size_t better_than_op = 0;
    for (size_t i = 0; i < levels; i++){
        better_than_op += better(prices[i], op.price);
    }

    for (size_t n = 0; n < NUM_N; n++){
        for (size_t kk = 0; kk < NUM_K; kk++){
            size_t c = n * NUM_K + kk;
            size_t N = N_TIERS[n];
            size_t cap = N + K_TIERS[kk];
            std::vector<uint32_t> &held = sym.check_held[op.is_buy][c];
            auto at = std::find(held.begin(), held.end(), op.price);

            if (op.level_created){
                bool inside = !held.empty() && better(op.price, held.back());
                bool right_behind = (better_than_op == held.size());
                if (inside || (right_behind && held.size() < cap)){
                    auto pos = std::find_if(held.begin(), held.end(), [&](uint32_t p){ return better(op.price, p); });
                    held.insert(pos, op.price);
                    if (held.size() > cap){
                        cx.moved[c] += orders_at(held.back());
                        held.pop_back();
                    }
                }
                else{
                    cx.slow[c] = true;
                }
            }
            else if (op.level_removed){
                if (at != held.end()){
                    held.erase(at);
                    while (held.size() < N && held.size() < levels){
                        uint32_t next = prices[held.size()]; // best level not held yet
                        ASSERT(std::find(held.begin(), held.end(), next) == held.end());
                        cx.moved[c] += orders_at(next);
                        held.push_back(next);
                    }
                }
                else{
                    cx.slow[c] = true;
                }
            }
            else if (at == held.end()){
                cx.slow[c] = true;
            }

            // what's held is always the best levels in a row, between N and N+k of them, and the counters agree
            Window &w = sym.win[op.is_buy];
            ASSERT(held.size() == w.held[c]);
            ASSERT(held.size() <= cap);
            ASSERT(held.size() >= std::min(N, levels));
            int64_t sum = 0;
            for (size_t i = 0; i < held.size(); i++){
                ASSERT(held[i] == prices[i]);
                sum += orders[i];
            }
            ASSERT(sum == w.orders[c]);
        }
    }

    Window &w = sym.win[op.is_buy];
    ASSERT(w.full == (levels >= MAX_HELD));
    if (w.full){
        ASSERT(w.boundary == prices[MAX_HELD - 1]);
    }
}

static void run_op(Symbol &sym, const Op &op, MsgEffect &fx, CheckEffect *cx){
    apply_op(sym, op, fx);
    if (cx){
        check_op(sym, op, *cx);
    }
}

// applies 1 book-changing message op by op, so each op sees the book right after itself
// false = its order wasn't in the book, nothing changed (0 of these on a real day)
// cx = nullptr unless --check
static bool apply_msg(Symbol &sym, const std::vector<uint8_t> &msg, MsgEffect &fx, CheckEffect *cx){
    BookModel &book = sym.book;
    uint8_t type = msg[0];
    uint64_t ref = read_u64_bigendian(&msg[11]); //@11 (U: the old order)

    if (type == 'A' || type == 'F'){
        bool is_buy = (msg[19] == 'B'); //@19
        uint32_t price = read_u32_bigendian(&msg[32]); //@32
        bool existed = book.has_level(is_buy, price);
        apply_to_book(book, msg);
        run_op(sym, Op{is_buy, price, !existed, false, 1}, fx, cx);
        return true;
    }

    bool is_buy = false;
    uint32_t price = 0;
    if (!book.find_order(ref, is_buy, price)){
        apply_to_book(book, msg); // so the model still counts the miss
        return false;
    }

    if (type == 'U'){
        // split into its 2 halves like the RTL does, so a level the delete frees is gone before the add
        uint64_t new_ref = read_u64_bigendian(&msg[19]); //@19
        uint32_t shares = read_u32_bigendian(&msg[27]); //@27 new total
        uint32_t new_price = read_u32_bigendian(&msg[31]); //@31
        book.del_order(ref);
        run_op(sym, Op{is_buy, price, false, !book.has_level(is_buy, price), -1}, fx, cx);
        bool existed = book.has_level(is_buy, new_price);
        book.add_order(new_ref, is_buy, new_price, shares);
        run_op(sym, Op{is_buy, new_price, !existed, false, 1}, fx, cx);
        return true;
    }

    // E, C, X, D
    apply_to_book(book, msg);
    bool order_gone = !book.has_order(ref);
    run_op(sym, Op{is_buy, price, false, !book.has_level(is_buy, price), order_gone ? -1 : 0}, fx, cx);
    return true;
}

static void account(Symbol &sym, const MsgEffect &fx, std::vector<Tier> &tiers){
    for (size_t c = 0; c < NUM_CFG; c++){
        sym.peak[c] = std::max(sym.peak[c], sym.win[0].orders[c] + sym.win[1].orders[c]);
    }
    sym.peak[WHOLE_BOOK] = std::max(sym.peak[WHOLE_BOOK], (int64_t)sym.book.live_orders());

    for (size_t s = sym.first_tier; s < NUM_S; s++){
        Tier &t = tiers[s];
        t.messages++;
        for (size_t c = 0; c <= NUM_CFG; c++){
            t.live[c] += fx.delta[c];
            t.peak[c] = std::max(t.peak[c], t.live[c]);
        }
        for (size_t c = 0; c < NUM_CFG; c++){
            t.slow[c] += fx.slow[c];
            t.moved[c] += fx.moved[c];
            t.ms_dram[c] += fx.slow[c] + fx.moved[c];
        }
        t.live_levels += fx.level_delta;
        t.peak_levels = std::max(t.peak_levels, t.live_levels);
    }
}

static void close_ms(std::vector<Tier> &tiers){
    for (Tier &t : tiers){
        for (size_t c = 0; c < NUM_CFG; c++){
            t.ms_dram_peak[c] = std::max(t.ms_dram_peak[c], t.ms_dram[c]);
            t.ms_dram[c] = 0;
        }
    }
}

// R (stock directory): stock symbol @11, 8 chars right-padded with spaces
static void save_ticker(char *ticker, const std::vector<uint8_t> &msg){
    for (int i = 0; i < 8; i++){
        char c = (char)msg[11 + i];
        ticker[i] = (c == ' ') ? '\0' : c;
    }
    ticker[8] = '\0';
}

int main(int argc, char **argv){
    bool check = (argc == 3 && std::strcmp(argv[2], "--check") == 0);
    if (argc != 2 && !check){
        std::fprintf(stderr, "usage: %s <NASDAQ_ITCH50.gz> [--check]\n", argv[0]);
        return 2;
    }

    auto t0 = std::chrono::steady_clock::now();

    std::vector<uint64_t> book_msgs(NUM_LOCATES, 0);
    std::vector<std::array<char, 9>> tickers(NUM_LOCATES);
    std::vector<std::unique_ptr<Symbol>> syms(NUM_LOCATES);
    std::vector<Tier> tiers(NUM_S);
    std::vector<size_t> ranked; // active locates, busiest first

    try{
        // pass 1: rank the symbols, since S = the S busiest and that's only known once the day is over
        {
            ItchFileReader rd(argv[1]);
            std::vector<uint8_t> msg;
            while (rd.next(msg)){
                uint16_t locate = read_u16_bigendian(&msg[1]); //@1
                if (msg[0] == 'R'){
                    save_ticker(tickers[locate].data(), msg);
                }
                else if (is_book_changing(msg[0])){
                    book_msgs[locate]++;
                }
            }
        }
        for (size_t loc = 0; loc < NUM_LOCATES; loc++){
            if (book_msgs[loc] > 0){
                ranked.push_back(loc);
            }
        }
        std::sort(ranked.begin(), ranked.end(), [&](size_t a, size_t b){
            return book_msgs[a] > book_msgs[b];
        });
        for (size_t r = 0; r < ranked.size(); r++){
            syms[ranked[r]] = std::make_unique<Symbol>();
            size_t s = 0;
            while (r >= S_TIERS[s]){
                s++;
            }
            syms[ranked[r]]->first_tier = s;
        }

        // pass 2: replay with the windows
        ItchFileReader rd(argv[1]);
        std::vector<uint8_t> msg;
        uint64_t cur_ms = 0;
        while (rd.next(msg)){
            if (!is_book_changing(msg[0])){
                continue;
            }
            uint16_t locate = read_u16_bigendian(&msg[1]); //@1
            uint64_t ms = read_u48_bigendian(&msg[5]) / NS_PER_MS; //@5 timestamp
            if (ms != cur_ms){
                close_ms(tiers);
                cur_ms = ms;
            }

            Symbol &sym = *syms[locate];
            MsgEffect fx;
            CheckEffect cx;
            if (!apply_msg(sym, msg, fx, check ? &cx : nullptr)){
                continue;
            }
            account(sym, fx, tiers);
            if (check){
                for (size_t c = 0; c < NUM_CFG; c++){
                    ASSERT(fx.moved[c] == cx.moved[c]);
                    ASSERT(fx.slow[c] == cx.slow[c]);
                }
            }
        }
        close_ms(tiers);
    }
    catch (const std::exception &e){
        std::fprintf(stderr, "FAILED: %s\n", e.what());
        return 1;
    }

    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    std::printf("symbols with book activity: %zu\n", ranked.size());
    std::printf("where each S tier ends (busiest first by book messages):\n");
    for (size_t s = 0; s < NUM_S; s++){
        size_t count = std::min(S_TIERS[s], ranked.size());
        if (s > 0 && count == std::min(S_TIERS[s - 1], ranked.size())){
            continue; // fewer active symbols than this S, same rows as the last tier
        }
        size_t last = ranked[count - 1];
        std::printf("  S=%zu ends at %s (%llu book msgs), covers %.1f%% of book msgs\n", count, tickers[last].data(),
            (unsigned long long)book_msgs[last], 100.0 * tiers[s].messages / tiers[NUM_S - 1].messages);
    }

    std::printf("\nS N k orders_shared orders_partitioned orders_uniform on_chip_Mb fast_path_pct moved_orders busiest_ms_dram\n");
    for (size_t s = 0; s < NUM_S; s++){
        const Tier &t = tiers[s];
        size_t count = std::min(S_TIERS[s], ranked.size());
        if (s > 0 && count == std::min(S_TIERS[s - 1], ranked.size())){
            continue;
        }

        for (size_t c = 0; c <= NUM_CFG; c++){
            // partitioned = each symbol gets its own region sized to its own peak (known from a past day)
            // uniform = every symbol gets a region the size of the biggest one (simplest addressing)
            int64_t partitioned = 0;
            int64_t biggest = 0;
            for (size_t r = 0; r < count; r++){
                partitioned += syms[ranked[r]]->peak[c];
                biggest = std::max(biggest, syms[ranked[r]]->peak[c]);
            }
            int64_t uniform = biggest * (int64_t)count;

            if (c == WHOLE_BOOK){
                double mb = (t.peak[c] * ORDER_BITS + t.peak_levels * LEVEL_BITS) / MBIT;
                std::printf("%zu all - %lld %lld %lld %.2f 100.00 0 0\n", count, (long long)t.peak[c],
                    (long long)partitioned, (long long)uniform, mb);
                continue;
            }

            // a window is fixed slots: 2 sides x (N+k) levels per symbol
            size_t N = N_TIERS[c / NUM_K];
            size_t k = K_TIERS[c % NUM_K];
            uint64_t level_slots = (uint64_t)count * 2 * (N + k);
            double mb = (t.peak[c] * ORDER_BITS + level_slots * LEVEL_BITS) / MBIT;
            double fast = 100.0 * (1.0 - (double)t.slow[c] / t.messages);
            std::printf("%zu %zu %zu %lld %lld %lld %.2f %.2f %llu %llu\n", count, N, k, (long long)t.peak[c],
                (long long)partitioned, (long long)uniform, mb, fast, (unsigned long long)t.moved[c],
                (unsigned long long)t.ms_dram_peak[c]);
        }
    }

    std::printf("\nelapsed: %.1f s%s\n", secs, check ? " (--check passed)" : "");
    return 0;
}
