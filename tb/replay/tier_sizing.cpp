// sizes a multi-symbol tiered book against a real day
// tiered = only the best N levels per side of the S busiest symbols live on chip, everything deeper lives in DRAM
// for every (S, N) it measures:
// - on-chip orders at the worst moment of the day (1 pool shared by every symbol, and 1 partition per symbol)
// - on-chip Mb for those orders plus the level slots
// - fast path %: book messages that only touch levels already on chip
// - orders moved between chip and DRAM (a window level empties so the next one gets pulled up, or a new level pushes the Nth one out)
// - DRAM accesses in the busiest millisecond (slow path messages + moved orders)
// this is the table for the quants: they say which S and N the strategy needs, this says what it costs
/*
clang++ -std=c++17 -O2 -Wall -Wextra -o tb/replay/tier_sizing tb/replay/tier_sizing.cpp tb/replay/itch_file_reader.cpp -lz
./tb/replay/tier_sizing ~/data/itch/12302019.NASDAQ_ITCH50.gz
--check recounts every window from scratch after every message (slow, for small files)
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
static constexpr size_t NMAX = 100; // the deepest N, a message past it can't touch any window
static constexpr size_t WHOLE_BOOK = NUM_N; // extra column: every level on chip (what we'd need without tiering)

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

// 1 side's on-chip window
struct Window{
    int64_t top[NUM_N] = {}; // orders in this side's best N_TIERS[n] levels
    bool full = false; // the side has at least NMAX levels, so boundary is a real price
    uint32_t boundary = 0; // price of the NMAX-th best level
};

struct Symbol{
    BookModel book;
    Window win[2]; // [is_buy]
    int64_t peak[NUM_N + 1] = {}; // most orders at once in its top N (both sides), last = whole book
    size_t first_tier = 0; // smallest S tier this symbol is in
};

// totals over the S busiest symbols, 1 per S tier
struct Tier{
    uint64_t messages = 0;
    int64_t live[NUM_N + 1] = {}; // on-chip orders right now
    int64_t peak[NUM_N + 1] = {}; // most at once (1 shared pool)
    uint64_t slow[NUM_N] = {}; // book messages that touched a level past the window
    uint64_t moved[NUM_N] = {}; // orders pulled up from DRAM or pushed out to it
    uint64_t ms_dram[NUM_N] = {}; // DRAM accesses so far in the current ms
    uint64_t ms_dram_peak[NUM_N] = {};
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
    int64_t delta[NUM_N + 1] = {}; // change in on-chip orders
    uint64_t moved[NUM_N] = {};
    size_t rank = 0; // deepest level it touched (NMAX = past every window)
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

    // past the NMAX-th level nothing in any window moves, so skip the walk (most of a deep book's traffic)
    if (w.full && worse(op.price, w.boundary, op.is_buy)){
        fx.rank = NMAX;
        return;
    }

    // same levels as before: only the windows that hold this level change, and only by the order
    if (!op.level_created && !op.level_removed){
        size_t r = sym.book.rank_of(op.is_buy, op.price, NMAX);
        fx.rank = std::max(fx.rank, r);
        for (size_t n = 0; n < NUM_N; n++){
            if (r < N_TIERS[n]){
                w.top[n] += op.order_delta;
                fx.delta[n] += op.order_delta;
            }
        }
        return;
    }

    // a level came or went, so everything under it shifted 1 rank: recount the windows
    // NMAX+1 deep so the level just past the deepest window is known (that's the one that crosses the edge)
    uint32_t prices[NMAX + 1];
    uint32_t orders[NMAX + 1];
    size_t k = sym.book.top_levels(op.is_buy, NMAX + 1, prices, orders);
    size_t levels = op.is_buy ? sym.book.bid_level_count() : sym.book.ask_level_count();

    size_t r = 0;
    while (r < k && worse(op.price, prices[r], op.is_buy)){
        r++;
    }
    fx.rank = std::max(fx.rank, r);

    int64_t prefix = 0;
    size_t i = 0;
    for (size_t n = 0; n < NUM_N; n++){
        size_t N = N_TIERS[n];
        for (; i < std::min(N, k); i++){
            prefix += orders[i];
        }
        fx.delta[n] += prefix - w.top[n];
        w.top[n] = prefix;

        if (r < N){
            // a window level emptied: the next level down gets pulled up from DRAM
            if (op.level_removed && levels >= N){
                fx.moved[n] += orders[N - 1];
            }
            // a new level inside the window: the one it pushed past the edge goes out to DRAM
            if (op.level_created && levels > N){
                fx.moved[n] += orders[N];
            }
        }
    }

    w.full = (levels >= NMAX);
    if (w.full){
        w.boundary = prices[NMAX - 1];
    }
}

// applies 1 book-changing message op by op, so each op sees the book right after itself
// false = its order wasn't in the book, nothing changed (0 of these on a real day)
static bool apply_msg(Symbol &sym, const std::vector<uint8_t> &msg, MsgEffect &fx){
    BookModel &book = sym.book;
    uint8_t type = msg[0];
    uint64_t ref = read_u64_bigendian(&msg[11]); //@11 (U: the old order)

    if (type == 'A' || type == 'F'){
        bool is_buy = (msg[19] == 'B'); //@19
        uint32_t price = read_u32_bigendian(&msg[32]); //@32
        bool existed = book.has_level(is_buy, price);
        apply_to_book(book, msg);
        apply_op(sym, Op{is_buy, price, !existed, false, 1}, fx);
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
        apply_op(sym, Op{is_buy, price, false, !book.has_level(is_buy, price), -1}, fx);
        bool existed = book.has_level(is_buy, new_price);
        book.add_order(new_ref, is_buy, new_price, shares);
        apply_op(sym, Op{is_buy, new_price, !existed, false, 1}, fx);
        return true;
    }

    // E, C, X, D
    apply_to_book(book, msg);
    bool order_gone = !book.has_order(ref);
    apply_op(sym, Op{is_buy, price, false, !book.has_level(is_buy, price), order_gone ? -1 : 0}, fx);
    return true;
}

static void account(Symbol &sym, const MsgEffect &fx, std::vector<Tier> &tiers){
    for (size_t n = 0; n < NUM_N; n++){
        sym.peak[n] = std::max(sym.peak[n], sym.win[0].top[n] + sym.win[1].top[n]);
    }
    sym.peak[WHOLE_BOOK] = std::max(sym.peak[WHOLE_BOOK], (int64_t)sym.book.live_orders());

    for (size_t s = sym.first_tier; s < NUM_S; s++){
        Tier &t = tiers[s];
        t.messages++;
        for (size_t n = 0; n <= NUM_N; n++){
            t.live[n] += fx.delta[n];
            t.peak[n] = std::max(t.peak[n], t.live[n]);
        }
        for (size_t n = 0; n < NUM_N; n++){
            bool slow = (fx.rank >= N_TIERS[n]);
            t.slow[n] += slow;
            t.moved[n] += fx.moved[n];
            t.ms_dram[n] += slow + fx.moved[n];
        }
        t.live_levels += fx.level_delta;
        t.peak_levels = std::max(t.peak_levels, t.live_levels);
    }
}

static void close_ms(std::vector<Tier> &tiers){
    for (Tier &t : tiers){
        for (size_t n = 0; n < NUM_N; n++){
            t.ms_dram_peak[n] = std::max(t.ms_dram_peak[n], t.ms_dram[n]);
            t.ms_dram[n] = 0;
        }
    }
}

// --check: the slow way, to prove the incremental windows right
// best NMAX+1 levels of both sides, taken before and after a message
struct Snapshot{
    uint32_t prices[2][NMAX + 1];
    uint32_t orders[2][NMAX + 1];
    size_t k[2];
};

static void take_snapshot(BookModel &book, Snapshot &s){
    for (int b = 0; b < 2; b++){
        s.k[b] = book.top_levels(b, NMAX + 1, s.prices[b], s.orders[b]);
    }
}

static bool has_price(const uint32_t *prices, size_t count, uint32_t price){
    return std::find(prices, prices + count, price) != prices + count;
}

// orders in levels that are in a's best N but not b's best N, while still in b's book
// (a level missing from b entirely was the one the message created or removed, so it never crossed the edge)
static uint64_t crossed(const Snapshot &a, const Snapshot &b, int side, size_t N){
    uint64_t moved = 0;
    for (size_t i = 0; i < std::min(N, a.k[side]); i++){
        uint32_t p = a.prices[side][i];
        if (!has_price(b.prices[side], std::min(N, b.k[side]), p) && has_price(b.prices[side], b.k[side], p)){
            moved += a.orders[side][i];
        }
    }
    return moved;
}

static void check_windows(Symbol &sym, const MsgEffect &fx, const Snapshot &before, bool is_replace){
    Snapshot after;
    take_snapshot(sym.book, after);

    for (size_t n = 0; n < NUM_N; n++){
        ASSERT((int64_t)sym.book.orders_in_top_levels(N_TIERS[n]) == sym.win[0].top[n] + sym.win[1].top[n]);

        // a U is 2 ops and its delete can bounce a level out and back in, so before/after only adds up for 1 op
        if (!is_replace){
            uint64_t moved = 0;
            for (int b = 0; b < 2; b++){
                moved += crossed(after, before, b, N_TIERS[n]) + crossed(before, after, b, N_TIERS[n]);
            }
            ASSERT(fx.moved[n] == moved);
        }
    }
    for (int b = 0; b < 2; b++){
        size_t levels = b ? sym.book.bid_level_count() : sym.book.ask_level_count();
        ASSERT(sym.win[b].full == (levels >= NMAX));
        if (sym.win[b].full){
            ASSERT(sym.win[b].boundary == after.prices[b][NMAX - 1]);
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
            Snapshot before;
            if (check){
                take_snapshot(sym.book, before);
            }
            MsgEffect fx;
            if (!apply_msg(sym, msg, fx)){
                continue;
            }
            account(sym, fx, tiers);
            if (check){
                check_windows(sym, fx, before, msg[0] == 'U');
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

    std::printf("\nS N orders_shared orders_partitioned orders_uniform on_chip_Mb fast_path_pct moved_orders busiest_ms_dram\n");
    for (size_t s = 0; s < NUM_S; s++){
        const Tier &t = tiers[s];
        size_t count = std::min(S_TIERS[s], ranked.size());
        if (s > 0 && count == std::min(S_TIERS[s - 1], ranked.size())){
            continue;
        }

        for (size_t n = 0; n <= NUM_N; n++){
            // partitioned = each symbol gets its own region sized to its own peak (known from a past day)
            // uniform = every symbol gets a region the size of the biggest one (simplest addressing)
            int64_t partitioned = 0;
            int64_t biggest = 0;
            for (size_t r = 0; r < count; r++){
                partitioned += syms[ranked[r]]->peak[n];
                biggest = std::max(biggest, syms[ranked[r]]->peak[n]);
            }
            int64_t uniform = biggest * (int64_t)count;

            if (n == WHOLE_BOOK){
                double mb = (t.peak[n] * ORDER_BITS + t.peak_levels * LEVEL_BITS) / MBIT;
                std::printf("%zu all %lld %lld %lld %.2f 100.00 0 0\n", count, (long long)t.peak[n],
                    (long long)partitioned, (long long)uniform, mb);
                continue;
            }

            // a window is fixed slots: 2 sides x N levels per symbol
            uint64_t level_slots = (uint64_t)count * 2 * N_TIERS[n];
            double mb = (t.peak[n] * ORDER_BITS + level_slots * LEVEL_BITS) / MBIT;
            double fast = 100.0 * (1.0 - (double)t.slow[n] / t.messages);
            std::printf("%zu %zu %lld %lld %lld %.2f %.2f %llu %llu\n", count, N_TIERS[n], (long long)t.peak[n],
                (long long)partitioned, (long long)uniform, mb, fast, (unsigned long long)t.moved[n],
                (unsigned long long)t.ms_dram_peak[n]);
        }
    }

    std::printf("\nelapsed: %.1f s%s\n", secs, check ? " (--check passed)" : "");
    return 0;
}
