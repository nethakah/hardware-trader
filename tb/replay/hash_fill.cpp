// how full can a shared on-chip order pool get before a hashed insert has nowhere to go
// replays the real day for 1 tiering config (S busiest symbols, N to N+k levels per side on chip, same rules as tier_sizing)
// and pushes every order that's on chip through pools of B buckets x 4 entries, 1 pool per (scheme, B):
// - fold: today's hash_order_ref (XOR the 16b chunks of the ref), 1 bucket per ref
// - mult: a multiply hash (spreads any pattern of refs), 1 bucket per ref
// - 2-choice: both of those, the order goes in whichever of its 2 buckets has more room, a lookup reads both
// an insert into a full bucket (both full for 2-choice) is an overflow: the RTL would drop that order
// so the answer per scheme is the smallest B with 0 overflows all day, and what that costs in URAM
/*
clang++ -std=c++17 -O2 -Wall -Wextra -o tb/replay/hash_fill tb/replay/hash_fill.cpp tb/replay/itch_file_reader.cpp -lz
./tb/replay/hash_fill ~/data/itch/12302019.NASDAQ_ITCH50.gz [S N k]
--check recounts the on-chip orders the slow way after every message, --selftest runs the hand-worked bucket cases and exits
*/

#include "itch_file_reader.hpp"
#include "itch_to_model.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

static constexpr size_t NUM_LOCATES = 1 << 16; // stock_locate is 16b
static constexpr int WAYS = 4; // entries per bucket, same as the RTL's L3
static constexpr size_t MAX_HELD = 200; // walk depth cap, way past any N+k this gets run with

// bucket = 640b (4 x 160b order_entry_t); a URAM is 4096 deep x 72b, so 1 bucket row spans 9 URAMs side by side
static constexpr uint64_t BUCKET_BITS = 640;
static constexpr uint64_t URAM_DEPTH = 4096;
static constexpr uint64_t URAMS_PER_ROW = 9; // ceil(640 / 72)
static constexpr double MBIT = 1024.0 * 1024.0;

// pool sizes in buckets: multiples of 1 URAM's depth so every one of them is a whole number of URAMs
static constexpr uint32_t SIZES[] = {6144, 8192, 12288, 16384, 24576, 32768, 49152, 65536};

enum Scheme { FOLD, MULT, TWO_CHOICE, NUM_SCHEMES };
static const char *SCHEME_NAME[] = {"fold", "mult", "2-choice"};

// same idea as hash_order_ref in msg_pkg.sv, widened to 16 bits
static uint32_t fold16(uint64_t ref){
    return (uint32_t)((ref ^ (ref >> 16) ^ (ref >> 32) ^ (ref >> 48)) & 0xFFFF);
}

// Fibonacci multiply: the top bits of ref * 2^64/phi depend on every bit of ref
static uint32_t mult32(uint64_t ref){
    return (uint32_t)((ref * 0x9E3779B97F4A7C15ull) >> 32);
}

// maps a hash onto [0, B) with a multiply instead of a modulo (works for any B, cheap in hardware)
static uint32_t reduce(uint32_t h, uint32_t bits, uint32_t B){
    return (uint32_t)(((uint64_t)h * B) >> bits);
}

struct Pool{
    Scheme scheme;
    uint32_t B;
    std::vector<uint8_t> fill; // entries used in each bucket
    std::unordered_map<uint64_t, uint32_t> where; // ref -> bucket, for refs that got in
    uint64_t overflows = 0;
    uint64_t live = 0; // orders that should be on chip (in the pool or overflowed)
    uint64_t peak_live = 0;
    uint64_t full_buckets = 0;
    uint64_t peak_full_buckets = 0;

    Pool(Scheme s, uint32_t b) : scheme(s), B(b), fill(b, 0) {}

    uint32_t h1(uint64_t ref) const { return reduce(fold16(ref), 16, B); }
    uint32_t h2(uint64_t ref) const { return reduce(mult32(ref), 32, B); }

    void insert(uint64_t ref){
        live++;
        uint32_t b;
        if (scheme == FOLD){
            b = h1(ref);
        }
        else if (scheme == MULT){
            b = h2(ref);
        }
        else{
            uint32_t a = h1(ref), c = h2(ref);
            b = (fill[c] < fill[a]) ? c : a; // ties go to the first, so 2 equal buckets never cost a second write port
        }
        if (fill[b] == WAYS){
            overflows++;
            return;
        }
        fill[b]++;
        if (fill[b] == WAYS){
            full_buckets++;
        }
        where[ref] = b;
    }

    // peaks are taken between messages, same as tier_sizing
    void end_msg(){
        peak_live = std::max(peak_live, live);
        peak_full_buckets = std::max(peak_full_buckets, full_buckets);
    }

    void remove(uint64_t ref){
        ASSERT(live > 0);
        live--;
        auto i = where.find(ref);
        if (i == where.end()){
            return; // it overflowed on the way in, so it never took a slot
        }
        if (fill[i->second] == WAYS){
            full_buckets--;
        }
        fill[i->second]--;
        where.erase(i);
    }
};

// 1 side of 1 symbol: which levels are on chip, and the refs resting at every level
struct Side{
    size_t held = 0; // the best `held` levels are on chip
    std::unordered_map<uint32_t, std::vector<uint64_t>> refs_at; // price -> refs, every level not just held ones
};

struct Symbol{
    BookModel book;
    Side side[2]; // [is_buy]
    bool tracked = false; // 1 of the S busiest
};

struct Config{
    size_t S = 100;
    size_t N = 25;
    size_t k = 5;
};

static std::vector<Pool> pools;

static void pool_insert(uint64_t ref){
    for (Pool &p : pools){
        p.insert(ref);
    }
}

static void pool_remove(uint64_t ref){
    for (Pool &p : pools){
        p.remove(ref);
    }
}

static void erase_ref(std::vector<uint64_t> &v, uint64_t ref){
    auto i = std::find(v.begin(), v.end(), ref);
    ASSERT(i != v.end());
    *i = v.back();
    v.pop_back();
}

static uint32_t price_at_rank(BookModel &book, bool is_buy, size_t rank){
    uint32_t prices[MAX_HELD + 1];
    uint32_t orders[MAX_HELD + 1];
    size_t got = book.top_levels(is_buy, rank + 1, prices, orders);
    ASSERT(got == rank + 1);
    return prices[rank];
}

// an order joins its side; the book already has it
static void on_add(Symbol &sym, const Config &cfg, bool is_buy, uint32_t price, uint64_t ref, bool level_created){
    Side &sd = sym.side[is_buy];
    sd.refs_at[price].push_back(ref);
    size_t r = sym.book.rank_of(is_buy, price, MAX_HELD);
    size_t cap = cfg.N + cfg.k;

    if (!level_created){
        if (r < sd.held){
            pool_insert(ref);
        }
        return;
    }
    // same window rules as tier_sizing
    if (r < sd.held || (r == sd.held && sd.held < cap)){
        sd.held++;
        // evict before inserting, so the pool never needs room for both at once
        if (sd.held > cap){
            // the level that just got pushed to rank cap goes out to DRAM, every order in it leaves the pool
            uint32_t out = price_at_rank(sym.book, is_buy, cap);
            for (uint64_t x : sd.refs_at[out]){
                pool_remove(x);
            }
            sd.held = cap;
        }
        pool_insert(ref);
    }
}

// an order leaves its side; `was_held` is from before the book changed
static void on_remove(Symbol &sym, const Config &cfg, bool is_buy, uint32_t price, uint64_t ref, bool was_held, bool level_removed){
    Side &sd = sym.side[is_buy];
    erase_ref(sd.refs_at[price], ref);
    if (level_removed){
        ASSERT(sd.refs_at[price].empty());
        sd.refs_at.erase(price);
    }
    if (was_held){
        pool_remove(ref);
    }
    if (level_removed && was_held){
        sd.held--;
        size_t levels = is_buy ? sym.book.bid_level_count() : sym.book.ask_level_count();
        // only refill once it's under N (the hysteresis), pulling every order of the next level up from DRAM
        while (sd.held < cfg.N && sd.held < levels){
            uint32_t in = price_at_rank(sym.book, is_buy, sd.held);
            for (uint64_t x : sd.refs_at[in]){
                pool_insert(x);
            }
            sd.held++;
        }
    }
}

static bool is_held(Symbol &sym, bool is_buy, uint32_t price){
    return sym.book.rank_of(is_buy, price, MAX_HELD) < sym.side[is_buy].held;
}

// applies 1 book-changing message to a tracked symbol, keeping the pool in step
static void apply_msg(Symbol &sym, const Config &cfg, const std::vector<uint8_t> &msg){
    BookModel &book = sym.book;
    uint8_t type = msg[0];
    uint64_t ref = read_u64_bigendian(&msg[11]); //@11 (U: the old order)

    if (type == 'A' || type == 'F'){
        bool is_buy = (msg[19] == 'B'); //@19
        uint32_t price = read_u32_bigendian(&msg[32]); //@32
        bool existed = book.has_level(is_buy, price);
        apply_to_book(book, msg);
        on_add(sym, cfg, is_buy, price, ref, !existed);
        return;
    }

    bool is_buy = false;
    uint32_t price = 0;
    if (!book.find_order(ref, is_buy, price)){
        apply_to_book(book, msg);
        return;
    }
    bool was_held = is_held(sym, is_buy, price);

    if (type == 'U'){
        uint64_t new_ref = read_u64_bigendian(&msg[19]); //@19
        uint32_t shares = read_u32_bigendian(&msg[27]); //@27 new total
        uint32_t new_price = read_u32_bigendian(&msg[31]); //@31
        book.del_order(ref);
        on_remove(sym, cfg, is_buy, price, ref, was_held, !book.has_level(is_buy, price));
        bool existed = book.has_level(is_buy, new_price);
        book.add_order(new_ref, is_buy, new_price, shares);
        on_add(sym, cfg, is_buy, new_price, new_ref, !existed);
        return;
    }

    // E, C, X, D
    apply_to_book(book, msg);
    if (!book.has_order(ref)){
        on_remove(sym, cfg, is_buy, price, ref, was_held, !book.has_level(is_buy, price));
    }
}

// --check: the on-chip orders the slow way, from the book alone
static uint64_t onchip_slow(BookModel &book, const Symbol &sym){
    uint64_t n = 0;
    for (int b = 0; b < 2; b++){
        uint32_t prices[MAX_HELD + 1];
        uint32_t orders[MAX_HELD + 1];
        size_t got = book.top_levels(b, sym.side[b].held, prices, orders);
        ASSERT(got == sym.side[b].held);
        for (size_t i = 0; i < got; i++){
            n += orders[i];
        }
    }
    return n;
}

// hand-worked bucket cases: pools of 4 buckets so every outcome can be checked by hand
static int selftest(){
    int fails = 0;
    auto expect = [&](uint64_t got, uint64_t want, const char *what){
        if (got != want){
            std::printf("FAILED %s: got %llu, want %llu\n", what, (unsigned long long)got, (unsigned long long)want);
            fails++;
        }
    };

    // 5 refs that fold to the same 16b value land in the same fold bucket: the 5th has nowhere to go
    std::vector<uint64_t> same_fold;
    for (uint64_t hi = 1; same_fold.size() < 5; hi++){
        same_fold.push_back((hi << 16) | hi); // chunks hi and hi XOR to 0, so every one of these folds to 0
    }
    Pool fold(FOLD, 4);
    Pool two(TWO_CHOICE, 4);
    for (uint64_t r : same_fold){
        fold.insert(r);
        two.insert(r);
    }
    expect(fold.overflows, 1, "fold: 5 refs into 1 bucket of 4 overflows once");
    bool second_differs = false;
    for (uint64_t r : same_fold){
        second_differs |= (two.h2(r) != two.h1(r));
    }
    expect(second_differs, 1, "these refs have a different 2nd bucket");
    expect(two.overflows, 0, "2-choice: the 5th goes to its 2nd bucket");

    // deleting frees the slot: the same 5th ref fits after 1 delete
    fold.remove(same_fold[0]);
    fold.insert(same_fold[0] + (1ull << 32) + (1ull << 48)); // still folds to 0 (2 more equal chunks)
    expect(fold.overflows, 1, "fold: after a delete the next one fits");
    expect(fold.live, 5, "live count");

    // a ref that overflowed holds no slot, so deleting it must not free someone else's
    Pool tiny(FOLD, 1);
    for (int i = 0; i < 5; i++){
        tiny.insert(100 + i);
    }
    tiny.remove(104); // the one that overflowed
    expect(tiny.fill[0], 4, "deleting an overflowed ref frees nothing");
    tiny.insert(200);
    expect(tiny.overflows, 2, "bucket still full");

    // 2-choice picks the emptier bucket, ties go to the first
    Pool pick(TWO_CHOICE, 4);
    uint64_t r = 0;
    for (uint64_t x : same_fold){
        if (pick.h1(x) != pick.h2(x)){
            r = x;
            break;
        }
    }
    expect(r != 0, 1, "found a ref with 2 different buckets");
    uint32_t a = pick.h1(r), c = pick.h2(r);
    pick.fill[a] = 2;
    pick.fill[c] = 1;
    pick.insert(r);
    expect(pick.where[r], c, "goes to the emptier bucket");
    pick.remove(r);
    pick.fill[c] = 2;
    pick.insert(r);
    expect(pick.where[r], a, "tie goes to the first");

    std::printf("%s (selftest failures: %d)\n", fails ? "FAILED" : "PASSED", fails);
    return fails ? 1 : 0;
}

int main(int argc, char **argv){
    if (argc >= 2 && std::strcmp(argv[1], "--selftest") == 0){
        return selftest();
    }
    if (argc < 2){
        std::fprintf(stderr, "usage: %s <NASDAQ_ITCH50.gz> [S N k] [--check] | --selftest\n", argv[0]);
        return 2;
    }
    Config cfg;
    bool check = false;
    std::vector<size_t> nums;
    for (int i = 2; i < argc; i++){
        if (std::strcmp(argv[i], "--check") == 0){
            check = true;
        }
        else{
            nums.push_back((size_t)std::strtoull(argv[i], nullptr, 10));
        }
    }
    if (nums.size() == 3){
        cfg.S = nums[0];
        cfg.N = nums[1];
        cfg.k = nums[2];
    }
    ASSERT(cfg.N >= 1 && cfg.N + cfg.k < MAX_HELD);

    for (int s = 0; s < NUM_SCHEMES; s++){
        for (uint32_t B : SIZES){
            pools.emplace_back((Scheme)s, B);
        }
    }

    std::vector<uint64_t> book_msgs(NUM_LOCATES, 0);
    std::vector<std::unique_ptr<Symbol>> syms(NUM_LOCATES);
    std::unordered_set<uint64_t> live_refs; // every live ref in the market, to see if refs repeat across symbols
    uint64_t cross_symbol_repeats = 0;

    try{
        // pass 1: rank the symbols by book messages, same as tier_sizing
        {
            ItchFileReader rd(argv[1]);
            std::vector<uint8_t> msg;
            while (rd.next(msg)){
                if (is_book_changing(msg[0])){
                    book_msgs[read_u16_bigendian(&msg[1])]++; //@1 stock_locate
                }
            }
        }
        std::vector<size_t> ranked;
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
            syms[ranked[r]]->tracked = (r < cfg.S);
        }

        // pass 2
        ItchFileReader rd(argv[1]);
        std::vector<uint8_t> msg;
        while (rd.next(msg)){
            uint8_t type = msg[0];
            if (!is_book_changing(type)){
                continue;
            }
            uint16_t locate = read_u16_bigendian(&msg[1]); //@1
            uint64_t ref = read_u64_bigendian(&msg[11]); //@11

            // refs across the whole market: an add whose ref is already live somewhere else
            if (type == 'A' || type == 'F'){
                cross_symbol_repeats += !live_refs.insert(ref).second;
            }
            else if (type == 'U'){
                uint64_t new_ref = read_u64_bigendian(&msg[19]); //@19
                live_refs.erase(ref);
                cross_symbol_repeats += !live_refs.insert(new_ref).second;
            }

            Symbol &sym = *syms[locate];
            if (!sym.tracked){
                apply_to_book(sym.book, msg);
                if (type != 'A' && type != 'F' && type != 'U' && !sym.book.has_order(ref)){
                    live_refs.erase(ref);
                }
                continue;
            }
            apply_msg(sym, cfg, msg);
            for (Pool &p : pools){
                p.end_msg();
            }
            if (type != 'A' && type != 'F' && type != 'U' && !sym.book.has_order(ref)){
                live_refs.erase(ref);
            }

            if (check){
                // every pool sees the same inserts, so pool 0's live count is the on-chip total; recount it over all tracked symbols
                uint64_t total = 0;
                for (size_t r = 0; r < std::min(cfg.S, ranked.size()); r++){
                    total += onchip_slow(syms[ranked[r]]->book, *syms[ranked[r]]);
                }
                ASSERT(pools[0].live == total);
                for (const Pool &p : pools){
                    ASSERT(p.live == pools[0].live);
                    ASSERT(p.where.size() + p.overflows >= p.live);
                }
                // the biggest 2-choice pool never overflows on a test file, so it must hold exactly the refs at held levels
                const Pool &big = pools.back();
                if (big.overflows == 0){
                    ASSERT(big.where.size() == big.live);
                    for (int b = 0; b < 2; b++){
                        uint32_t prices[MAX_HELD + 1];
                        uint32_t orders[MAX_HELD + 1];
                        size_t got = sym.book.top_levels(b, sym.side[b].held, prices, orders);
                        for (size_t i = 0; i < got; i++){
                            const std::vector<uint64_t> &v = sym.side[b].refs_at.at(prices[i]);
                            ASSERT(v.size() == orders[i]);
                            for (uint64_t x : v){
                                ASSERT(big.where.count(x) == 1);
                            }
                        }
                    }
                }
                for (int b = 0; b < 2; b++){
                    size_t levels = b ? sym.book.bid_level_count() : sym.book.ask_level_count();
                    ASSERT(sym.side[b].held <= cfg.N + cfg.k);
                    ASSERT(sym.side[b].held >= std::min(cfg.N, levels));
                    ASSERT(sym.side[b].refs_at.size() == levels);
                }
            }
        }
    }
    catch (const std::exception &e){
        std::fprintf(stderr, "FAILED: %s\n", e.what());
        return 1;
    }

    std::printf("config: top %zu symbols, %zu levels per side + %zu spare\n", cfg.S, cfg.N, cfg.k);
    std::printf("peak orders on chip: %llu\n", (unsigned long long)pools[0].peak_live);
    std::printf("adds whose ref was already live in another symbol: %llu\n\n", (unsigned long long)cross_symbol_repeats);
    std::printf("scheme buckets entries fill_at_peak_pct URAMs Mb overflows peak_full_buckets\n");
    for (const Pool &p : pools){
        double fill = 100.0 * p.peak_live / (p.B * (double)WAYS);
        uint64_t urams = (p.B / URAM_DEPTH) * URAMS_PER_ROW;
        double mb = p.B * BUCKET_BITS / MBIT;
        std::printf("%s %u %u %.1f %llu %.2f %llu %llu\n", SCHEME_NAME[p.scheme], p.B, p.B * WAYS, fill,
            (unsigned long long)urams, mb, (unsigned long long)p.overflows, (unsigned long long)p.peak_full_buckets);
    }
    std::printf("\n(xczu7ev has 96 URAMs, 27 Mb)%s\n", check ? " (--check passed)" : "");
    return 0;
}
