# Build Log (since August 2026 - RTL begun)

---

### log-1: FSM (2026-08-03)
- From what I've considered, I could do the parser in 2 different ways: 1. FSM, and 2. a speculative approach.
- Originally, I assumed the FSM (finite-state-machine) approach, which uses 1 shared decoder. Here, a state reg tracks whether the incoming byte fed is a type code or a body byte, a counter tracks position in the message, and some routing sends the byte to the right field. This is an attempt to be cheap in area and allow latency to be ~1 cycle after the final byte.
- I discovered the speculative approach in an online paper by Ruixuan Zhang [https://doi.org/10.36227/techrxiv.174803766.68744651/v1], where it's almost the opposite approach. Here, there's an instantiated dedicated decoder PER message type which all run in parallel from the very "0th" byte. This decoder checks the byte against its own type and only the matching decoder keeps going. The claim is 1-cycle latency without ANY state-based routing delay as proposed in my approach.
- Once the pipeline works end-to-end, I'm hopeful to return to this speculative approach instead and implement it into the same AXI stream I've built, then measure both on the ZCU104 board since Zhang's paper doesn't publish any comparative area figures against an FSM baseline. Then through 2 parser microarchitectures, I can quantify the area-latency tradeoff.

### log-2: ITCH 5.0 Spec (2026-08-03)
- Every single byte offset and field length in the RTL MUST trace to a table in NASDAQ's official specification 5.0 [https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHSpecification.pdf]. 
- There's quite a few useful architectural resources that base their information on a 4.x version, like a Columbia 2013 paper I found [https://www.cs.columbia.edu/~sedwards/classes/2013/4840/reports/Itch.pdf]. For specificity, the 4.x tables have different offsets so modeling those would be wrong today.

### log-3: B2B (2026-08-03)
- Exchange feeds don't pause; the final byte of a message is followed by the type byte of the next. 
- If the FSM needs an idle cycle to reset its counter or asserts a valid too late, we won't catch it in a testbench that simulates with gaps once a real DMA (Direct-Memory-Access engine) feeds it continuously.
- Thus, I've decided for the FSM to jump directly from the final body byte right back to the `READ_TYPE` state with no sort of IDLE state that we typically see in RTL. 

### log-4: The Xilinx ZCU104 (2026-08-03)
- All thanks to my research lab at CMU, I'll be accessing a ZCU104, which carries a XCZU7EV-2FFVC1156 Zynq UltraScale+ MPSoC, which contains roughly 230K LUTs, 11 Mb of BRAM, 27 Mb of UltraRAM, on a 16nm process at speed grade -2, from what I discovered online.
- Looking at similar-topic projects repos, I've seen an xc7z020, which this is already ~4x the logic, ~8x the on-chip memory, and a whole process generation faster.
- Due to this opportunity, I'm changing the software baseline. The PS (Processing System - the real ARM CPU hardened into the chip: 4 Cortex-A53 cores at ~1.2 GHz) vs PL (Programmable Logic) comparison will be against the chip's 1.2 GHz A53.

### log-5: Verilator/C++ (2026-08-03)
- I've chosen to write testbenches in C++ against Verilator models, instead of the easier cocotb (Python), despite only knowing C!
- Now it's not conventional simulation, it's compilation that essentially translates synthesizeable SV into a C++ class. I'm going for an ordinary C++ program that will set inputs, toggle the clock, and assert on outputs.
- Why? Well, it's fast, and C++ verification is far more popular in HFT firms. Besides that, Verilator's linter feels considerably stricter to read my code and report problems in the text.
- A caveat: Verilator is 2-state (using (0,1) instead of (0,1,X,Z)), so unitialized register bugs don't surface like in Icarus Verilog since there's a forced 0 or 1 instead of X warnings. 

### log-6: L3 vs L2 Memory (2026-08-03)
- For reference: L3 = Level 3 = every indivudal order tracked separately by its order reference number; L2 = Level 2 = orders aggregated by price level with their identities discarded.
- This order book has 2 memory needs. The L3 book maps order reference numbers to order details, which is super memory hungry. The L2 ladder is way smaller.
- Thanks to the ZCU104, UltraRAM (a UltraScale+ primitive), we get 288 Kb blocks, which is roughly ~8x denser than a 36 Kb BRAM, and natively 72 bits wide by 4096 deep. Hence, the L3 table can hold hundreds of THOUSANDS of live order entirely on-chip.
- Without UltraScale+ silicon, I'd pull back to BRAM on 7-series parts likely, but luckily, I'll be using URAM for the large table and BRAM for the small one, rejecting BRAM-only!

### log-7: DMA Ingress (2026-08-03)
- The current scope feeds the pipeline from DDR (the 2GB of DRAM hardened next to the chip attached to the PS side) through a PS to PL (from processor side to fabric side) AXI-DMA engine. In other words, software running on the A53s will load a file of ITCH messages into memory, then the DMA engine streams that memory out on its own as an AXI4-Stream with no CPU involvement per byte.
- Thus, the path is: ITCH file -> software -> DDR4 -> AXI-DMA -> AXI-Stream -> my parser -> my order book -> signal.
- Key thing to note is that backpressure is lossless here because if the parser deasserts `tready`, the DMA pauses so data sits in DRAM with nothing dropped. 

### log-8: Packaging for AXI4-Stream Data (2026-08-03)
- The parser's output payload is a packed struct on `tdata` instead of separate ports, even though multiple fields works fine, since an IP that is actively expecting a SINGLE payload bus makes things a bit unideal.

### log-9: Message Length Derivations (2026-08-03)
- MoldUDP64 (as referenced by the NASDAQ specification) prefixes ITCH messages with a 2-byte length field. Hence, the deframer technically hand the parser the length, and then we don't really need the lookup table. But I'm opting to derive the length myself.
- Reason 1: if my parser doesn't depend on framing data, it'll work smoother with any source (testbench bytes, raw replays, deframer, no deframer, etc.).
- Reason 2: Cross checking always helps!
- Since msg_length() as written is a combinational lookup completed in parallel and in the same cycle the type byte arrives, so there's no latency overhead here. A comparator would cost some area and I'd have to figure out what to do on mismatch, but either way the latency (in cycles) is fine.

### log-10: Wire Format (2026-08-03)
- The parser converts on-wire encodings to internal representations, and the raw protocol format disappears downstream. More specifically, the ASCII message type byte is a 4-bit enum, the Buy/Sell is a single bit. So all protocol knowledge is designed to live in ONE module, maybe this will be more valuable on a speculation of revised type codes or feeding the same orderbook a different exchange protocol.
- Although, price is NOT decoded (still raw) and the tracking number is dropped entirely (NASDAQ's spec says its Nasdaq-internal so its a dead wire to worry about).

### log-11: Deconstructing Messages (2026-08-03)
- I'm keeping explicit (~60) case arms, one per byte to route that byte into a specific part of a specific field. It's verbose and I could collapse it in the future (shift incoming bytes into a buffer and extract fields once message completes, use macros to generate repetitive arms, generate RTL from machine-readable spec descriptions, etc.), BUT I want every line to map to exactly ONE row of a spec table.
- Any later optimization should be checked against this explicit version which is verifiable by inspection. We'll go for correctness first, and compress later. 

### log-12: Sync Active LO Reset (2026-08-03)
- Registers reset syncrhonously on clock edge, using the active-low version, `rst_n`. It's recommended on UltraScale devices for arhitectural purposes: the flip-flop primitives have a dedicated sync reset input, so using a sync reset costs no extra logic while a typically async reset would have to route differently.
- And a second choice is part of this, we only reset signals that must be deterministic. Namely: FSM state, byte counter, output valid. I've opted NOT to reset the ~325 (now ~384 with word alignment by 2026-08-05) payload flip-flops, leaving it more to a "who cares until they're written" philosophy, since resetting them costs area and timing for absolutely no purpose.
- In the case of ASIC though, the ASIC libraries would prefer async assert with sync deassert since reset must take effect before the clock is running. I currently have sights to test my parser in my research lab via Cadence flows (to get a PPA measurement (Power, Performance, Area)), where Genus might honestly object to this design choice. 

### log-13: FIFO Async (2026-08-04)
- The 2 clocks meet at the pipeline's ingress (AXI-DMA delivers at PS's AXI-HP inferface clock but the core will run at something faster).
- It makes sense to not limit a latency-based project to that slower domain's clock, and tick-to-signal is going to be measured at cycles*clk_period in nanoseconds. CDC gets me that result much better.
- We cant wire 2 domains directly since things WILL become metastable in enough time. 

### log-14: FIFO Architecture (2026-08-05)
- Something I realized is that the actual data never crosses dangerously.
- In particular, writing stores a byte into `mem[slot]` at the w_clk edge, and that byte obviously doesn't change for many cycles. Only the pointers cross, so I really just needed to worry about the `empty` and `full` flags so the pointers know whether there's things to read/write respectively.
- The pointers here are multi-bit, which is the problem since that allows for metastability where something like 01111 to 10000 can give us 11111 which isn't a value we ever actually held.
- I implemented the standard gray-code fix (consecutive values differ in exactly 1 bit) so we'll resolve uncertain bits to the old or new one which are real positions for the pointer.
- I was confused how this is solid but the key inisght is the FIFO pointer moves by ONE per cycle always, so a pointer cannot jump by 3 for example and break the guarantee given by gray code.
- Hence stale w_ptr in read domain makes FIFO look emptier than it is, so reader waits, and a stale r_ptr in write domain similarly. So we NEVER read data that's not there or overwrite data, the worst it gets is a wasted cycle.
- I included a ptr_gray for the crossing (for safe encoding) and also a synchronized ptr_Gray copy on the far side since the signal from that "other" clock isn't usable until we pass thru 2 flops so we give metastability a full clock to decay.
- I made the pointers $clog2(DEPTH)+1 with that extra bit so we have a "lap counter" which allows us to understand full/empty properly. (From what I understand as of now, this is also why we need DEPTH to be a power of 2).

### log-15: FIFO Not Converting Gray to Binary (2026-08-05)
- One way we could understand the `full` flag is by converting the scrambled gray back to binary (so binary[i] = XOR of all gray bits at i and above i).
- Instead, since `gray = binary ^ (binary >> 1)`, we can gather that the top bit is flipped directly and the bit below it as well, while every lower bit is untouched. So we just need to worry about the top 2 bits and compute an equality with it.
- I picked this for SPEED. It's more elegant to write it out and use a conversion function, but an XOR chain like that that grows with ptr width is taxing when we are measuring in nanoseconds of latency.

### log-16: FIFO Async Read on r_data for FWFT (2026-08-05)
- I opted to do the memory read combinationally, which infers LUTRAM instead of BRAM.
- The AXI-Stream contract wires !empty to s_axis_tvalid and r_data to s_axis_tdata. Since we need tdata valid and tvalid high, with a registered read we know empty will deassert 1 cycle before r_data, so we cannot assert tvalid over stale old data - it's wrong.
- This async read gives FWFT (First-Word Fall-Through) so the head is always present on the output when the FIFO is NONEMPTY, so the 2 signals are consistent with no other logic.
- Note here the cost of LUTs instead of a BRAM block. But thanks to the board I'm getting access to, this is quite negligible.

### log-17: FIFO Shallowness (2026-08-05)
- DEPTH=16 right now and in this scope it doesn't need to grow.
- CDC FIFO needs enough depth to cover synchronizer latency (ptr takes 2-3 cycles to become visible across boundary so flags can be stale briefly)
- Deep FIFOs have to absorb bursts which I just don't need here. Since we're having DMA ingress, backpressure is lossless (log-7), so when FIFO fills then full asserts and DMA pauses and data waits in DDR4 with NOTHING dropped. 
- Something tangentially related and interesting about deep buffering through, you'd think a real live feed needs it since it doesn't pause, but in HFT having stale messages is catostrophic in its own respect. Hence its actually preferable to drop and resync, and hopefully just have a pipeline fast enough to not need buffering, using gap detection for problems.

### log-18: Skid Buffer for Parser Output (2026-08-05)
- AXI4-Stream needs smth to hold tvalid with stable tdata until consumer asserts tready.
- The parser cant freeze while bytes keep arriving, so we'll park the message in the skid buffer while the book stalls.
- The skid buffer has 2 slots and s_tready comes from a registered state (not combinationally from m_tready).
- This should just cost me 1 cycle of latency, which is usually a net win since latency = cycles × period and breaking the chain raises the achievable clock.
- W/o the skid buffer here, m_axis_tready from the order book feeds combinationally back into the parser's s_axis_tready — and in a long pipeline those combinational ready-paths chain together across every stage, and that path gets long until it lands on the critical path, and then Fmax drops. A skid buffer registers the ready signal, breaking the chain. 

### log-19: Backpressure Chain Closure (2026-08-05)
- Wrote `s_axis_tready = !(fsm_tvalid && !fsm_tready)` into the parser.
- This makes the parser stop consuming bytes when it's holding output which the skid buffer cannot current take in.
- skid fills --> parser stops consuming --> FIFO fills --> DMA pauses = lossless directly from DDR4 (msgs stay in RAM untouched until we're actually ready to read them so nothing is lost)

### log-20: Padded msg_t to 384 bits (2026-08-05)
- Updated from 325 bits to 384 bits because I want every field to start on a 32-bit boundary.
- Since we're using Verilator, and any signal wider than 64 bits is an array of uint32_t words. Without this padding, things that span multiple words would need a shift and stitch type of code mechanism, which is just messy.
- With it padded, every field is 1 whole word or 2, so extraction is at MOST a shift+mask.
- This does cost me ~59 flip flops with no latency impact, so that's fine given the hardware I have access to here, and its standard for structs crossing hardware/software boundary (like how C compilers pad structs).
- Also had to group sub-byte fields since having 1-bit fields between multi-byte fields misaligns things.

### log-21: Skid Buffer Latency Measured (2026-08-06)
- I completed a test end-to-end. 36 bytes in, `m_axis_tvalid` asserts 1 cycle after the final byte, holds for exactly 1 cycle, then drops. This means the buffer latches and drains correctly, so the predictive cost in log-18 is now confiremd!

### log-22: The testbench polling for conditions (2026-08-06)
- Rather than counting cycles (I got worried hardcoding tick "x" times would break once pipeline depth changes), I wrote a `wait_for_msg()` function that ticks until `m_axis_tvalid` asserts (with a timeout of course), and then returns the number of cycles waited. 
- Small architectural thing: we read expectations from the same struct that generated input bytes so no copies to worry about in terms of sync-ing.

### log-23: Verified the generator before the RTL (2026-08-06)
- I took the message builder for the TB, hex-dumped it, and then checked byte-by-byte against ITCH spec tables before using it on the parser.
- I thought this was a good idea that might come in handy again, since if we are measuring using this "generator," it's crucial we calibrate it first or it throws everything off. Hence the generator will not cause any bugs in it of itself!

### log-24: Verifying the parser randomized (2026-08-10)
- 100,000 messages passed with random fiedl values, streamed b2b, and checked in every field against pre-determined expectations at generation time of those messages.
- It's a regression, not a stress test, since the seed is fixed and printed on failure so we can reproduce them, and every msg is checked rather than counted.

### log-25: Contracts for testbench (2026-08-13)
- Thanks to 15-122 this summer I felt obligated to make the C++ code proveably correct (or as much as I could). So I added REQUIRES/ENSURES (using assert()) so I can check preconditions and postconditions.

### log-26: Parser verified!!! (2026-08-13)
- Six tests passed A,E,D individually, back-to-back A to E to D, backpressure with mid-stream stalling, and finally 100,000 randomized tests with mixed-type random fields!
- Found 2 RTL bugs (bug-05, bug-06) which were AXI violations on each port.
- Takeaways!: Need to make sure both sides of AXI interface respect the handshake, can't have the producer or consumer end up "lying" to one another.
- Parser is DONE; I've decided to postpone F/C/X/U message types for now and just maintain A/E/D to build the working book so we can get to real numbers on the ZCU104. Wrap back around to finish the other message types afterwards.

### log-27: Async FIFO verified (2026-08-14)
- Tested: reset, 1-word crossing, fill/drain, 200 W/R pairs to wrap the wheel 12 times.
- No tick() here, used 2 clocks with coprime periods which increment by step() function so the edges go relative to each other.
- Measured synchronizer latency, `empty` deasserts around 24 time units (around 2 r_clk periods) post-write. So that's the 2-flop crossing cost.
- Small bug found in TB: I checked write being refused when full straight after the 16th write, but `full` was computedin the write domain from the sync'd read pointer so there's lag in the fill so the FIFO accepted the write. Instead I let it run until `full` asserts before checking refusal.
- I wanted to note that CDC flags are conservative but stale, meaning any logic that drives this FIFO has to respect the lagging of the flags by a couple of cycles. If you assume they update instantly, the FIFO gets driven into states it shouldn't be at.

### log-28: FIFO coverage gap (2026-08-15)
- For the async FIFO testbench, the 4 tests use SEQUENTIAL DATA and a single clock ratio (20/13 but adjustable to other coprime values).
- Untested still: randomized payloads; other clock ratios / drift patterns.
- Should be fine for now since the FIFO is agnostic with regards to data (we test moving 1-16 for any values so any structural bugs should be caught already). 
- Notes for me: revisit this if there are FIFO-esque bugs (no idea how this will look but we shall see) and update tests to randomize parameters afterwards.

### log-29: MoldUDP64 deframer verified (2026-08-15)
- 2 tests: 1 packet with 2 msg; 2 packets with a sequence jump for gap detecting.
- Just for reference, the deframer exists since the parser assumes byte 0 is a message type, even though the real data arrives formatted like: `[Session(10B)][Sequence(8B)][Count(2B)][Len(2B)][ITCH msg][Len(2B)][ITCH msg]...`. So we can't feed raw packets to the parser straight away, we need the deframer to strip the 20B header and all the 2B length prefixes.
- Also used a shift reg for every multi-byte field to keep the low bits then append the new byte. Then after N bytes the first byte received will walk to the top which is big-endian conversion easy and free.
- `s_axis_tlast` used for end-of-packet checking. Technically the FSM already knows the packet ends from the msg_count but this is a free check to make sure no packets were truncated or malformed along the way. It's redundant but free kind of like I did in log-9 cross-checking.

### log-30: Orderbook msg_pkg.sv (2026-08-15)
- The Columbia paper I referenced earlier in the logs happens to use an AVL for the L3 in order to get O(log n) with rebalance on insert. However, in the HFT context, this is not deterministic since the tree depth depends on how many orders are live meaning it is slow when the book is deep (which is precisely when it matters for us to not fail). 
- First thought was to use capped linear probing but it's actually bad too since dropping Adds will mess up later Executes entirely.
- Eventually got the right answer which is from existing FPGA hash-table literature, which is to widen the memory. We'll hold X entries in one word, read in a single access with all keys compared in parallel. Hence we're only taxed 1 memory read, 4 comparators (if we cap at 4), and get constant latency with no probing at all.
- Overflow will be handled by sizing instead of dropping orders since 27Mb of UltraRAM gives us 16,000+ live orders along with tracking an overflow counter as a status reg to make sure it cannot happen.
- Still deterministic, NOT average. 

### log-31: Order book structure (2026-08-15)
- L3 (book memory) holds all orders by reference number.
- L3 existence rationale: E/D only have a ref_num and no price/signal, so we have to lookup to get that information and apply changes to a price level.
- L2 (bid and ask levels) holds shares aggregated by price (each price has a level).
- L2 existence rationale: finding best bid by scanning every order on every message is not feasible, instead we can hash with parallel compare for constant time lookup.

### log-32: Top-of-book max/min (2026-08-16)
- Bids win by being higher, so top_bid_price resets at 0.
- Asks win by being lower, so top_ask_price resets at 0xFFFFFFFF (for 32b).

### log-33: Rescanning case (2026-08-16)
- Adding improves top of book only, so it's 1 comparison.
- We only track at the top, but when the level at the top of book is emptied then we know the new best will be the highest remaining bid but we don't track that anywhere (its at a hashed position so we can't just go "one level down" or anything like that), so we'd have to do a bounded scan of entries.
- Obviously tracking 2nd best means we track 3rd best etc. etc. so we can't do that.
- I considered a sorted structure but then adding is O(n) so that's not possible. So as of now I see no other architectural option than to accept that when a top level fully empties is the only time we are not working in constant O(1) time. And it's always 256 cycles so it's not THAT horrible. I'll update if I find a workaround that is better.

### log-34: Hash width (2026-08-17)
- Originally I narrowed the XOR fold to BOOK_ADDR_WIDTH but it caused a linting problem where 16 bits weren't utilized at all.
- Instead fold at full 16b width and then afterwards truncate to the address width so we use every bit to generate the result.

### log-35: Order book verification (2026-08-17)
- Verified with 11 tests: check reset baselines the price, check add will set top of book if it should, check add cannot worsen the top of book, check adding at the same price aggregates to one L2 level, check executing part of a level reduces shares only, check full execution of a level empties it and runs a rescan if top of book, check executing on unknown reference counts as a miss, check delete removes the order and rescans if top of book, check delete does not remove the level if there's remaining orders, check delete on an unknown reference counts as a miss, check the whole lifecycle.
- 2 bugs found (bug-07 and bug-08) about ask-side rescan not firing and testbench state leaking between states because memory is not reset in the RTL.
- Structured these tests by message type (ADD/EXC/DEL).
- Skipped randomized testing for now for the book, unlike the parser. Since with thousands of random cases I'd need to make a C++ reference model/program to check. Going to move onto the signal engine and then come back to this instead!

### log-38: trade_signal outline (2026-08-18)
- Looked into how HFT firms split work between hardware and software, since my instinct was that there's no way their FPGA teams configure actual strategies into fabric.
- It seems, although the industry is very convulated and mysterious, it does seem that it follows the obvious pattern of software deciding/encoding algorithms and strategies while hardware decides when to fire things. So I modeled this module after that: cfg_* are preloaded order details, which would be configured by the software via AXI-Lite (encoding things into the memory directly so we can access it in the hardware easily).
- The in-fabric strategy here is just comparators that allow those preloaded values to work as fast as possible. I could be wrong in terms of scope but it was the best I could come up with in terms of getting close to HFT infra.
- Some things are also gates for pre-trade risk checks, like cfg_size_min for preventing slippage (only firing if we have enough shares to be filled completely), and cfg_spread_max to not trade in a market with an overly large spread, and cfg_armed as a killswitch to stop trading immediately.

### log-39: book_valid gate (2026-08-18)
- For firing in `trade_signal.sv`, I made the condition `if (book_valid && conditions_ok)`. You could just check the various conditions, but that would emit an order on every single clock cycle, which would be hundreds of millions per second at something like 300 MHz. 
- Instead, `book_valid` pulses once per market change so we do one order per market event and edge-triggered.

### log-40: SVA on modules (2026-08-18)
- Once again, thanks to 15-122 at CMU, I decided to incorporate something similar to contracts into the RTL too using `assume` and `assert` statements.
- Syntax was a bit new to me: `x |-> y` means if x then y on same cycle; `x |=> y` means if x then y on next cycle; `$past(x)` means x one cycle ago; `$stable(x)` means x unchanged since last cycle; `disable iff (!rst_n)` because we don't check during reset (`!` because active HI still remember).
- Using this in an `ifdef` type thing means we need `--assert +define+SIM` on the verilator build command to check them and include them respectively. 
- I believe some of these assertions would've caught bug-04, bug-06, and bug-07, and maybe more with some analysis!
- Did have a few hiccups with the assertions - make sure you write them right or you're going to be wondering whether the testbench or RTL or assertion is wrong, which was not fun (bug-09 but it happened far more times than I logged it).

### log-41: Complete pipeline integrated and verified (2026-08-19)
- `tick2trade_top.sv` connects everything together finally, barely any logic here of course mostly just wiring.
- Did 5 integration tests, which all passed.
- Did both clock domains in the same testbench (instead of a single tick() we conditionally tick the relevant clock).
- Widened ingress FIFO to 9 bits to include tlast too.
- FIFO to AXI-Stream is 4 lines and works perfectly thanks to log-16 (r_data is already valid when !empty  which is AXI's requirement precisely).

### log-42: Prepping for board (2026-08-19)
- Starting with loose 10ns constraint
- Plan: synthesize, read WNS (worst negative slack), compute = target - WNS, tighten, repeat until WNS approaches 0.
- DMA clock is configurable via PS in Zynq block design so I won't set it beforehand since we don't know what the cores might achieve.

### log-43: Synthesis failures (2026-08-19)
- book_mem at BOOK_ADDR_WIDTH=12 gives us 4096*4*160 = 2621440 bits. The elboration limit in Vivado 2024.2 for a single varaible is 1mil. 
- Big thing here is that it's actually not a capacity problem, since 2.6Mb against the 27Mb of URAM is fine, but it's a limit on how big a variable the tool can model before deciding what becomes RAM.
- Originally chose 12 with operational reasoning (related to log-30), but didn't take into account future tool limits. 
- Dropped this to BOOK_ADDR_WIDTH=10, so 1024*4 = 4096 live orders, which is under the limit. 
- The better fix would be to restructure the packed bucket into an unpacked outer dimension so we can have the full size originally scoped.

### log-44: Struct arrays won't infer as RAM (2026-08-20)
- Vivado built the L3 table of FFs and muxes which made synthesis so long.
- Tried `ram_style = "block"` but it was ignored due to "incorrect usage", which was the result of decomposing the packed array into per-field objects instead of memory words.
- Fixed it by making flat bit vector `logic[BUCKET_BITS-1:0] book_mem[NUM_BUCKETS]` and casting at the boundary `bucket_t'()`. The field access in the FSM is the same but the declaration just changed a bit to make Vivado agree. 
- Also realized I can't field-select off a cast (i.e. writing `level_t'(x).valid`).

### log-45: BRAM and URAM are 72b wide (2026-08-20)
- Inference worked from log-44 fix but BRAM still refused by Vivado.
- The bucket is 640 bits as is at this point, yet BRAM and URAM are natively 72 bits per port so there's a mismatch here.
- Unfortunately not fixable without changing the infra a lot here - 640b width is literally the design I picked since I want all 4 entries read in one access and compared in parallel, while narrowing it to fit would mean 4 sequential reads per lookup.
- Hence, log-6 is wrong. I was reasoning about capacity when the constraint now is port width, so I'm just accepting LUTRAM (especially since it's only 8.7% of the device), and after trying to research a bit more into this convulated space I do think real HFT matches that anyway - using LUTRAM for wide single-cycle access and BRAM for bulk state which we don't really have to worry about.

### log-46: L2 ladder collision feedback (2026-08-20)
- L3 buckets hold 4 entries so hash collisions have 3 fallbacks before things are lost.
- L2 has 1 slot per hash index so if a price hashes to a slot holding a different price then we never create that level and it's only tracked by level_collision_count.
- I didn't notice the asymmetry here, that 1 collision in L2 loses a price level while 4 before L3 loses an order.
- Mitigated this by sizing, moving LEVEL_ADDR_WIDTH to 10 instead of 8 so we now have 1024 slots, so a few dozen live levels occupy ~4% and collisions are even less likely.

### log-47: Symbol filtering (2026-08-20)
- We carreid stock_locate but never read it really.
- Two symbols (e.g. AAPL and MSFT) could have orders sharing the same hash table and ladders.
- To fix this I added cfg_stock_locate as input and made it so IDLE state only accepts matching messages. Hence, the order book is officially built to manage ONE ticker/company. Costed only 20 more LUTs.
- For multi-symbol structure, we'd need to index every part of this by stock_locate, and even at 100 symbols thats already 64Mb. In real production or if I had more budget or something, these orderbooks would be across devices/FPGAs.

### log-48: Timing out-of-context synthesis (2026-08-20)
- `report_timing_summary` via tcl scripts returned an empty table! `check_timing` explained it though, Vivado won't summarize a design that is mostly uncosntrained I/O which was inherent here since every port connects to other logic rather than a pin for now. Just use `report_timing` for synthesizing.
- Also needed to have HD.CLK_SRC since OOC has no clocker buffer so no clock delay model to look at to make timings make sense.
- Small thing that messed with me was that `set_property` with an invalid site name fails but SILENTLY. Make sure you check the correct real sites from `get_sites -filter {SITE_TYPE =~ *BUFG*}`.

### log-49: 294MHz post-route (2026-08-20)
- 10ns (+7.377) to 3ns post-synth met (..) to 3ns post_route violated (-0.336) to 3.4ns post-route met (+0.012).
- Post-synth said 381MHz and post-route said 294MHz. Post-route is the honest number.
- Critical path moved between stages.
- Final: 19914 LUTs (8.64%), 2615 FF (0.57%), 0 BRAM/URAM/DSP.

### log-50: Relaxing constraint made timing worse (2026-08-20)
- 3.4ns: met +0.012, path 3.300ns, 10 levels, 68% routing.
- 3.5ns: violated -0.102, path 3.414ns, 3 levels, 93% routing.
- I think a looser target makes the placer stop optimizing early so cells land further apart in the end, but we'll see as we progress through to block design stuff.

### log-51: AXI-Lite CSR block (2026-08-21)
- Wrote the rtl to drive the `cfg_*` ports.
- Big thing here to is AW/W are completely independent, so they can come at completely different times or orders.
- Register index is `addr[7:2]` since AXI-Lite is byte-addressed and each register is 4 bytes so the bottom 2 bits only select bytes within a word.
- Unmapped addresses don't do anything and read as 0 since I think erroring would cause more problems than necessary. So note to self to keep track of that please.
- `cfg_armed` resets to 0 so kill switch defaults to off and software must arm it for the fabric to fire.
- Made the `cfg_*` stuff internal wires now instead of ports, in the `_top` module, to wire things in properly now that we actually have the PS side to drive all that.

### log-52: 288MHz with CSR (2026-08-22)
- The ~220 registers and 34 new top level ports pushed post-route from +0.012ns to -0.082ns at 3.4ns.
- Tried `phys_opt_design -directive AggressiveExplore` which I saw online to help and it did recover 0.014ns but that means placement was already near optimal since it's such a small change.
- Hence, had to relax back to 3.5ns, closing at +0.024ns, and the placer found a 9-level path instead of 10, so somewhat of an improvement despite previously having issues! 
- Final results: 288MHz, 3.476ns, 20229 LUTs (8.78%), 2836 FF (0.62%), 0 BRAM/URAM/DSP.

### log-53: Routing vs Logic ceiling (2026-08-24)
- Latency measuring added ~220 registers, still closing at 3.5ns with +0.034ns slack, 288 MHz.
- Now the critical path is kind of different, from curr_level_reg to bid_levels LUTRAM write address. There's precisely zero logic levels, 0.080ns of gate delay, 3.188ns of wire, 97.6% routing.
- On running things, the placer outputted "Very high fanout net 'curr_level_reg[0]_rep__19_n_0' ... fanout 1080." I believe 1 reg bit has to reach 1080 LUTRAM address pins so that makes sense.
- There's not really any logic optimization fixes now because there is no logic, it's actually just a distance problem, which comes back to the cost of writing a 640b wide memory of 1280 distributed RAM primitives (mentioned in my log-44).
- 288 MHz is the ceiling using the memory architecture I made, not necessarily the ceiling for the logic. 
- I suppose it's worth mentioning that narrowing the bucket to bit BRAM would collapse that fanout but it'd cost us the same 4 sequential reads per lookup we knew about before.

### log-54: Packaged RTL with IP (2026-08-25)
- Need an IP to work with block design, which is what `package_ip.tcl` is for - wraps all `rtl/*.sv` into `fpga/ip/`.
- AXI4-Stream and AXI-Lite work accordingly via port name prefixes.
- `ipx::associate_bus_interfaces` was also needed so validation wouldn't complain about AXI interfaces, pairing s_axis to dma_clk and s_axi to core_clk fine.

### log-55: Block design; PS+DMA+tick2trade (2026-08-25)
- Zynq PS with ZCU104 preset, AXI-DMA in simple mode, and the IP packaged previously.
- There's 2 PL clocks so CDC functions on hardware: pl_clk0 at 100 MHz for DMA and AXI infra, and then pl_clk1 for core clock.
- Addr map: axi_dma S_AXI_LITE at 0xA000_0000; tick2trade s_axi at 0xA001_0000.
- Small thing to note is that the board preset version was 1.1 so make sure it lines up (`get_board_parts`).
- The ZCU104 preset seemed to also turn on M_AXI_GP1 or something of that sort which I don't use so I disabled that so we don't fail validation.

### log-56: Bring-up on the real ZCU104 (2026-08-25)
- PYNQ 3.1.1 was used; also `sudo -E python3` before running the python script so we keep the environment and sudo finds PYNQ's venv.
- CSR test passed fine and read back perfectly.
- Added `sw/gen_itch.cpp` to reproduce packet file using builders I already wrote in the testbench (`tb/itch_messages.hpp`). Compiled it on the board directly.
- `sw/run.py` is the main script here: programs the PL, configures over AXI-Lite, allocates DMA buffer, transfers, and reads counters.
- I found it kinda difficult when figuring out the architecture with PYNQ to understand `allocate()`, so just as a note to self, the normal numpy array lives in virtual memory which the OS might scatter but we need one contiguous physical region for this. Hence, I thought this would be just as easy in C, but quickly realized that is just not the case, since malloc() and similar functions do not let me do what I need here.

### log-57: Prices corrupted on hardware run (2026-08-25)
- Check bug-13; caused me a lot of problems and hours of debugging to be honest but quite a minor fix.

### log-58: 240 MHz in-system (2026-08-26)
- With CDC constraint working finally, critical path was book_mem again, same LUTRAM port as log-53.
- I tried 250 MHz but ended up with -0.152ns slack, so it missed. It's interesting since OOC closed 288 MHz so I figured 250 would actually leave a lot of positive slack but it did not. I believe this comes down to the fact that the PS occupies a fixed corner which the DMA has to reach and then my book is just pushed into what's left so those 1280 LUTRAM primitives spread far apart. From testing things, my path is 97% routing so it is obviously going to be the most likely to have congestion problems in the entire design.
- Ended up dropping pl_clk1 to 240 MHz, hoping it'd pass marginally and then drop to 235 MHz to have a safer amount of slack. Surprisingly, came back with +0.125ns, probably because relaxing gave the placer room and the path was faster like in log-50.
- Key results: WNS +0.125ns; WHS +0.010ns; 0 critical warnings.

### log-59: Measured on hardware (2026-08-26)
- Tested with: fire_count=1, best_bid=1230000, best_ask=1230500, spread=500, and every counter matching TEST3.
- Decision latency 8 cycles like with Verilator. So at 240 MHz, should be approximately 33ns from final byte of ITCH message to the `order_fire`.
- The simulation gave me 27.8ns but obviously that's against the 288 MHz Fmax which is standalone/OOC. So to compare, it's just the cycle count to look at, not nanoseconds.
- Block design utilization ended up at 21,536 LUTs (9.35%) and 1 BRAM (including the PS, DMA, interconnects). BRAM was the DMA's internal FIFO, so the project is still 0 BRAM like during simulation.
- This was just 1 packet though (96 B) and the FIFO didn't fill so this is quite a trivial testrun. Next up is doing a golden reference model and a randomized stream through the DMA.

### log-60: Randomized regression against golden model (2026-08-26)
- Added `tb/book_model.hpp` which is a model of the book in C++ using `std::map` instead of hashing and no capacity limit.
- TEST12 does 20,000 messages into both to compare every message.
- First time had a crossed market (flagged by SVA) because I set it up so it picks price and side independently from a range but that means bid could be above an ask. Fixed that by splitting the price range using `PRICE_BASE`.
- TEST13 covers overflow of the buckets, which mirrors hash_order_ref to pick refs that land in bucket 7. 

### log-61: Clean rebuild (2026-08-26)
- Tested rebuilding from an empty directory via the commited scripts in this repo.
```
create_project t2t_clean
set_property ip_repo_paths <repo>/fpga/ip
update_ip_catalog
source fpga/scripts/create_bd.tcl
```
- Worked perfectly with 0 errors and 0 critical warnings.
- Interesting though WNS was +0.043ns instead of +0.125ns from what I hand-built before this. Makes sense though since placement isn't deterministic when we do it like this.
- Small problem is rebuilding from `create_bd.tcl` reintroduces the CDC constraint issue (bug-13) so we do need to still have `tick2trade_bd.xdc`.

### log-62: Hardware regression + debug (2026-08-26)
- First thing I wanted to do was get some more randomization in since a lot of testing thus far has been quite fixed. So I extended `gen_itch.cpp` with `N` random messages using same mix as TEST12 and packed 50 per moldudp64 packet. Here, also we write `expected.txt` in the `sw/` directory with the final book state and `miss_count` which `run.py` compares against the CSR after the DMA.
- Everything matched except `miss_count`. See bug-15 for my troubles figuring that one out. After bug-15, everything matched and passed!
- Rebuilt clean with the RTL fix for `itch_parser.sv` and ended up with WNS of +0.130ns.
- This basically closes the project for now. 20k messages through DDR4, DMA, CDC, deframer, parser, book, signal - all matching a model with separate data structures.
- What's left to do: real NASDAQ ITCH data, get a true throughput number in hardware, set up an Ethernet front end so it's "wire2trade" like HFT, more randomized regression testing. If I'm feeling ambitious someday maybe multi-symbol functionality, but having measured ~64Mb for 100 symbols, that'd definitely take more devices or severely cutting capacity per symbol I suppose.

### log-63: Real NASDAQ data (2026-11-21)
- Everything so far has been synthetic (`gen_itch` and the random A/E/D streams), so I pulled an actual trading day from NASDAQ's public ITCH directory: `12302019.NASDAQ_ITCH50.gz`. Picked it because it's the smallest full day on there at 3.5 GB compressed (Dec 30, 2019, quiet holiday week). It lives in `~/data/itch/` and not in the repo since it's way too big for GitHub and not mine to redistribute anyway.
- Their `.md5sum` files 404 so I couldn't hash check it. Used `gzip -t` instead, which works since every gzip file ends with a CRC32 + length of the uncompressed data (same idea as the Ethernet FCS).
- The day file is really just MoldUDP64 message blocks with the 20-byte packet headers stripped (2-byte big-endian length, then the message), so `tb/replay/itch_file_reader` streams it one message at a time straight out of the .gz.
- `count_types` over the full day: 268,744,780 messages in 25s. First message is S 'O', last is S 'C', and every length matched the spec (including my A/E/D table in `msg_pkg.sv`).
- 98% of messages change the book: A 43.6%, D 42.6%, U 8.1%, E 2.1%, X 1.0%, F 0.6%, C 0.04%. My RTL only handles A/E/D, so that's 88.3% coverage, and U is the biggest thing missing.
- Interesting that there's ~20 deletes for every execution (114M D vs 5.8M E+C). Most orders get cancelled and never filled, which I guess is just market makers re-quoting constantly.
- 8,906 symbols that day (counted from R messages), so if I ever index the book directly by `stock_locate` it needs 14 bits since it goes past 8,192 (2^13).
- Big thing I didn't catch before: `msg_length()` returns 0 for anything that isn't A/E/D, and then the FSM just sits in READ_TYPE. Real data starts with an S message, so the parser would lose framing on message 1. Even just to skip a message I need its length, so all 23 types have to be in the table.

### log-64: Book model against a full day (2026-11-21)
- Extended `tb/book_model.hpp` to all 7 book-changing types:
    1. F is just an A with an MPID tacked on, so it goes through `add_order`.
    2. C is an E with an execution price, but the book still shrinks the order at its resting price, so it goes through `exc_order`.
    3. X is a partial cancel (`cancel_order`).
    4. U deletes the old order and adds a new ref (`replace_order`). U doesn't carry a side, so it has to come from the old order.
- Added `tb/replay/replay_book.cpp`, which runs one model per `stock_locate` across the whole day and prints how big the book actually gets.
- Made sure the upgrade didn't change anything for the old tests: `gen_itch 20000 12345` gives the same `expected.txt` the board matched in log-62.
- Results: 0 misses across 263,241,937 book messages, and 0 live orders at the close (everything gets cancelled or filled by end of day).
- Compared to what my RTL can hold:
    1. Most live orders in one symbol: 37,068 (AMZN) vs 4,096 in L3.
    2. Most price levels on one side: 4,227 (AAPL) vs 1,024 in the ladder.
    3. 30 symbols go over L3 and 16 go over the ladder.
    4. Biggest level was 2,000,098 shares, so 32-bit level totals are more than enough.
    5. Whole market peaks at 1,924,078 live orders, which is ~279 Mb, and the chip only has ~38 Mb of BRAM + URAM. So every symbol on chip is not happening.
- The interesting part is the top 10 levels only ever hold 158 to 474 orders for the busiest symbols, which is 50-235x less than the full book (AMZN: 158 vs 37,068). A full busy book is ~5.4 Mb so only about 5 would fit on chip, but keeping just the top 10 levels' orders on chip and the rest in DRAM would fit hundreds. So tiering is worth it if I want a lot of symbols.
- Takes about 4 min for the full day.
- Next: all 23 lengths in the parser, then X and U in the RTL, L3 to URAM, and the ladder to at least 4,227 slots a side (so 8,192).

### log-65: Every ITCH type through the parser (2026-11-21)
- Put all 23 lengths into `msg_length()` so the parser walks the body of every message, and `decode_type()` gives `MSG_NONE` for whatever the book doesn't use so it just gets dropped at the end of the message.
- F, C and X needed almost nothing. F is an A through @35 (MPID @36 skipped), C is an E through @30, and X has its cancelled shares @19 just like E's executed shares. In the book X is a partial E with no trade behind it, and the order keeps its place in line.
- The old RTL lost framing on the first non A/E/D message. New test hides an A, E and D between every skip type (random bodies so some bytes look like type codes) to prove it doesn't anymore.

### log-66: Mutation testing found a useless test (2026-11-21)
- Started breaking the RTL on purpose to check the tests actually catch things. Put bug-15 back in and the random stall test still passed, since 1 cycle stalls never fill the skid buffer, so the bug-15 path never even ran.
- Stalls come in bursts now (up to ~1,100 cycles, like a rescan), and bug-15, a missing locate filter, and `>=` vs `>` on the exact fill all get caught. The bursts can't chain back to back though, since the real book is always IDLE for a cycle between messages. The tb has to act like the real downstream, not just be random.
- Also added the unlikely edge cases: field extremes, junk bytes, reset mid-message, refs 0 and 2^64-1, prices of 1 and $200,000 right next to the empty book markers, and bucket slot reuse.

### log-67: U, order replace (2026-11-21)
- U means the old order is gone and a new ref takes over at a new price with new TOTAL shares. No side byte since the side can't change, so it comes from the old order. The book does it as a D on the old ref, then loops back as an A on the new ref (8 cycles, plus ~1,024 if it rescans).
- Between the 2 halves the top of book is something that never existed on the exchange, and `trade_signal` fires on `book_valid`, so it could fire on a book that never existed. `book_valid` stays LO until the add half lands, and still pulses once if the add overflows since the delete already changed the book. An assertion checks it never pulses mid-U.
- U is 8% of a real day, so rescans are the throughput problem from here.

### log-68: Halts fail closed (2026-11-21)
- H gives a symbol's state ('T' trading, 'H' halted, 'P' paused, 'Q' quotation only), sent for every symbol before the open and then whenever it changes. h is an operational halt on 1 market center, and only Nasdaq's ('Q') matters since that's where orders would go.
- Big question was block or allow before I've seen an H. The spec answers it: a symbol missing from the pre-open spin "should be treated as halted." So it's blocked out of reset until an H 'T'. Worst case that way is missing a trade instead of trading a halted stock.
- Handled in IDLE in 1 cycle and never touches the book. TEST5 (kill switch) started passing for the wrong reason once this went in (nothing fired because there was no H yet), so it sends an H 'T' first now.

### log-69: Gaps trip the kill switch (2026-11-21)
- A MoldUDP64 gap means lost packets that could've had anything for my symbol, and with no retransmit or snapshot (Nasdaq's GLIMPSE) yet, the book can't be trusted after that. So a gap clears `cfg_armed` and software has to look and re-arm.
- If a gap and a re-arm land on the same cycle, the gap wins.

### log-70: A real day through the RTL (2026-11-21)
- `replay_rtl` sends 1 symbol's messages from the real day through the whole `top` (packets in, book out) and checks the top of book, misses and trading state against the model after every message. `replay_book` also copies the RTL's hashing now, to see which symbols the RTL could hold all day.
- First thing it found (on a test file with a wide price range) was that RESCAN never looked at the ladder's last slot. The final compare and the write to the top of book land on the same cycle, so the write used the best from before slot 1023. The random tests never put a price in slot 1023 since they only used ~20 slots.
- Real day: only 2,415 of 8,892 symbols fit all day, and 6,400 of the rest died on ladder collisions, not L3. The price hash only ever hit 256 of the 1024 slots, because every price from $1 up is a whole penny (Reg NMS bans sub-penny quotes there) and 100 = 4*25, so the low 2 bits are always 0. That made 2 levels $2.56 apart always collide.
- So the ladder is indexed by tick now: `price >> 2` from $1 up (25 is odd, so any 1024 pennies in a row get 1024 different slots) and the price itself under $1. Now only levels exactly $10.24 apart share a slot, and 4,392 symbols fit all day. What's left is capacity: 4,095 have levels more than $10.24 apart and 405 get a 5th order in 1 bucket. Tiering fixes both since only the top levels need to be on chip.
- Since the ladder goes in tick order, the next level after the top empties is just the next tick out that has one, so RESCAN became a walk (usually a few cycles instead of ~1,030). It falls back to the full scan only if nothing turns up within 1024 ticks and the walk crossed $1, and a side that loses its last level goes empty right away.
- VALX (the busiest symbol that fits, 241,700 messages) matched the model after every message for the whole day.
- AAPL hits a ladder collision 762 messages in. On a collision the RTL still moves the top of book but doesn't publish it, so how the book fails closed when it runs out of room gets decided with the multi-symbol design.

### log-71: Sizing a multi-symbol book (2026-12-01)
- How many symbols and how many levels go on chip is the strategy's call, not mine, so `tier_sizing` measures the whole grid on the real day instead: the S busiest symbols x N levels per side on chip, everything deeper in DRAM. For each it reports peak on-chip orders, Mb, the % of messages that only touch on-chip levels (fast path), orders moved between chip and DRAM, and DRAM accesses in the busiest ms.
- 1 symbol (QQQ) is 1.6 Mb for the whole book, so no tiering needed. The top 10 fit with every level (13.4 Mb). The top 100 at 25 levels is 3.9 Mb and 93% fast path. The whole market only fits at 1 level (10.6 Mb, 46%).
- About half of all messages touch the best level, 10 levels catch ~85% and 25 catch 93-95%. Past that it's a lot of memory for a few %.
- Most messages isn't biggest book: QQQ is busiest but peaks at 8,847 orders, AMZN at 37,068. Entries already carry stock_locate, so 1 shared order pool works, and giving every symbol the biggest symbol's region is way off once S is big.
- DRAM per ms is fine (4,075 in the busiest ms at most), but the window edge thrashes: at all symbols x 10 levels, 86M orders move, a third of the day's book messages, because a level gets pushed out and pulled right back. Next is keeping a few spare slots past N before evicting, and measuring how full a 4-way hash pool really gets, since the Mb above assume 100%.
- Only messages inside the deepest window walk the levels, so `--check` recounts every window the slow way after every message. It caught all 5 bugs I put in on purpose.

### log-72: Hysteresis on the window edge (2026-12-19)
- At k=0 the chip holds exactly the best N levels, so a new best level pushes level N out to DRAM and the next level that empties pulls it right back. Now the chip holds between N and N+k: a new level only evicts once N+k are held, and it only refills once fewer than N are held.
- Real day, top 100 symbols at 25 levels: moved orders go 12.7M -> 4.0M (k=1) -> 2.2M (k=2) -> 0.77M (k=5), for 3.90 -> 4.15 Mb. Fast path goes up too (93.2 -> 93.9%) since there are never fewer than N held.
- The bouncing comes from the edge rule, not the depth: 100 symbols at 50 levels with k=0 still moves 16.4M.
- It costs more where k is big next to N: every symbol at 1 level goes 10.6 -> 36.5 Mb at k=5, since that's 6 levels held instead of 1.
- k=0 rows match the last run exactly. `--check` reruns the rules on a plain list of held prices after every op, a hand-worked edge case (1 bid bouncing 10 times: 20 / 1 / 0 / 0 moved for k = 0/1/2/5) pins the rules themselves, and 7 deliberate breaks each failed at least one of those.
- k is a parameter like N and S. First target: top 100, N=25, k=5.

### log-73: Heartbeats and end of session (2026-12-19)
- Drawing the FSMs turned up bug-16: a MoldUDP64 heartbeat (count 0) or end of session (0xFFFF) would've thrown the deframer off framing for the rest of the session. A live feed sends heartbeats whenever it's quiet, so this had to be fixed before the Ethernet front end.
- A heartbeat's seq is the seq of the next msg, so it moves the expected seq by 0 but still gets the gap check. That means a heartbeat can be the first thing that shows lost packets, and the kill switch trips on it like any other gap.
- 0xFFFF isn't a real count, so it doesn't get added to the expected seq (otherwise the next packet looks like a 65,535 msg gap).
- Only the header has a tlast check that resyncs for now. A real network will also truncate packets mid-msg, so every state resyncing on tlast goes in with the Ethernet front end.
- The 5 new tests failed on the old RTL, and 4 deliberate breaks of the fix (0xFFFF treated as a count, 0xFFFF added to expected, no resync after a truncated header, no error on a heartbeat with extra bytes) each failed at least one of them.

### log-74: Sizing the shared order pool (2026-12-20)
- log-71's Mb assumed the order pool could be 100% full. A hashed pool can't: an order whose bucket is full has nowhere to go even with free slots elsewhere. `hash_fill` replays the day for top 100 at 25 + 5 levels, pushes every on-chip order through 4-way pools of 6K to 64K buckets, and counts inserts that find their bucket full.
- Peak on chip is 23,602 orders. 0 refs repeat across symbols all day (Nasdaq refs are unique market-wide), so 1 pool keyed by ref alone works and the stock_locate in each entry is just a check.
- 1 hash (today's XOR fold, or a multiply hash) overflows at every size, still ~7K times at 65,536 buckets with the pool 9% full. Average fill doesn't matter, the busiest bucket does, and with 1 choice some bucket always gets a 5th order.
- 2 choices fixes it: hash the ref 2 ways, insert into the emptier bucket, and a lookup reads both. URAM is true dual-port, so both reads land in the same cycle and lookup latency doesn't change. 16,384 buckets still overflows 56 times, 24,576 never does (worst moment had 5 full buckets), 32,768 never does with 2 full at worst.
- Going with 2 choices and 32,768 buckets: a power of 2 so the bucket index is just bits of the hash, 72 of 96 URAMs, and more margin than 24,576 for a busier day. If both buckets are ever full anyway, the plan is to fail closed like a ladder collision does now: that order can't be tracked, so the book stops publishing for that symbol.
- Peak orders matched `tier_sizing` on all 14 fake and deep-day configs. The selftest and `--check` (on-chip orders recounted from the book after every message) plus that cross-check caught all 7 deliberate breaks, and the selftest's tie case turned out to be silently skipping itself until I made it search for a ref with 2 different buckets.

### log-75: Full RTL review (2026-12-19)
- Went through every module before building multi-symbol on top of it. 4 real bugs and 5 gaps:
    1. trade_signal is level-triggered: it fires on every book update while the conditions hold, so it keeps re-sending the same order at liquidity it already went after. Needs a gate before anything else.
    2. The book failed open after losing an order (bug-17).
    3. The FIFO crossing had no skew limit on the gray pointers (bug-18).
    4. A packet with an old seq (duplicate or reordered, normal on UDP and with A/B feeds) counts as a huge gap and its msgs go to the book a second time. Has to drop instead.
    5. The deframer only passes 1 payload byte every 2 cycles (`tready = !tvalid` leaves a dead cycle). Fine against the 100 MB/s DMA, not against 10G.
    6. The parser frames msgs from its own length table and never sees MoldUDP's boundaries, so 1 bad byte throws it off until it lands on a type byte by luck. A msg length of 0 makes the deframer swallow 65,535 bytes.
    7. Config writes aren't atomic (price, size, side are separate writes while armed), and status reads can tear (bid price and bid shares from different updates). Shadow registers + commit.
    8. The latency timers start from the most recent byte in, not the last byte of the msg that fired, so they read low.
    9. The book memories aren't cleared on reset or a symbol switch (fine today only because `run.py` reloads the bitstream).
- `book_ok` is sticky until reset instead of re-armable like a gap. A gap might not have touched our symbol, so software looking and re-arming makes sense, but a miss / overflow / collision on our symbol means an order is definitely gone and nothing in the feed brings it back. Recovering needs a fresh book (a reset, or a snapshot later).
- A collided add no longer moves the top: the top should only ever come from a level L2 has, otherwise the delete can't take it back off. The book is wrong either way after a collision, which is what `book_ok` is for.
- The CDC fix keeps the constraints on just the FIFO's paths, so any other crossing that shows up later gets timed (and fails) instead of being silently ignored by a blanket clock group.

### log-76: One-shot until there's a risk gate (2026-12-19)
- Firing again is fine when it's a new decision (3 sellers each posting 100 and we want all 300), but trade_signal can't tell new liquidity from liquidity it already sent an order at. Knowing that takes the exchange's acks and fills, which come with OUCH in phase 2.
- Real firms send thousands of orders a second, but each one goes through a pre-trade risk gate (position, open orders, rate limits, fat-finger caps; SEC 15c3-5 requires it). Until fills come back, the only thing to count is what's been sent, so for now 1 fire disarms and software re-arms.
- The risk gate replaces this in phase 2: a budget on what's sent (worst case, as if all of it filled), re-firing only when our side of the book changes, max order size, and fills / cancels from the exchange bringing the count back down. One-shot is that gate with a budget of 1.

### log-77: More SVAs, toward formal (2026-12-19)
- Tests only check what I thought to check. SVAs state rules that have to hold every cycle, so they catch the cases no test was written for, and they're exactly what a formal tool would try to prove for every possible input instead of just the ones the sims send.
- Added the rules each module should never break:
    - async_fifo: a gray pointer moves at most 1 bit per clock, it's always the gray code of its binary pointer, never more than DEPTH entries, the head doesn't change without a read.
    - skid buffer / deframer / parser: AXI tdata holds while waiting, byte counters stay inside their field, 1 packet counted per header, a gap pulse always comes from a header and moves gap_count, the parser's handoff into the skid buffer follows the AXI rule (bug-15 dropped msgs right there and no SVA saw it).
    - order_book: book_ok never comes back without a reset, an empty side has an empty top, publishes only come from the states that finish a msg, and every published top is a real level (its ladder slot has that exact price and total).
    - trade_signal / top_csr / top: every fire had price, size and spread all true, cfg registers only change on a write to them, armed only rises on a control write, B and R only answer a real request, and end to end nothing fires twice on 1 arm.
- The "published top is a real level" one failed on its first run and found bug-20.
- Checked they're real: 11 bugs put in on purpose (gray code a cycle late, the skid buffer overwriting a waiting output, bug-15 put back, packet_count += 2, the bug-20 publish, top shares missing the new order, book_ok coming back, a cfg write hitting 2 registers, firing without the size check, a fire not disarming, byte_count not resetting), all caught, 10 of them by an SVA. "Top shares missing the new order" was only caught by an SVA.
- Next step to real formal: these only run on what the sims send. SymbiYosys (open source, but needs the slang frontend for packages and structs) or JasperGold on the ECE machines would prove them for every input. The small modules (async_fifo, skid buffer, top_csr, deframer) can be fully proven; the book is too big for a full proof, so bounded checks there.

### log-78: Every seq once, every msg framed (2026-12-19)
- The end goal is a trading system that's formally verified, so each of these came with a rule an SVA can state, not just tests.
- Repeats (bug-21): the rule is every sequence number gets applied exactly once. A/B arbitration at real firms is built on the same idea, so this is also the front half of taking both feeds later. A sim-only tracker follows the seq of every msg the deframer walks and asserts the ones passed on go up strictly, which checks the skip logic independently of how it's written.
- Boundaries (bug-22): the deframer already knows every msg's length from MoldUDP, so passing it down as tlast costs 1 wire and turns the parser's framing from "trust my table" into "the table and the wire have to agree". SVAs: every packet tlast resyncs the deframer, every msg tlast resyncs the parser, and a msg only goes out when its length and tlast agree.
- A framing error disarms like a gap. A truncated packet loses msgs, but the next packet's seq still lines up, so the gap check never sees it.
- Full rate: the deframer was `tready = !tvalid`, a dead cycle after every payload byte (200 bytes took 399 cycles). It's the standard pipeline register now (`!tvalid || m_tready`), and the parser takes a byte in the same cycle the skid buffer takes a finished msg, so no bubble between msgs either. Not a bottleneck against the 100 MB/s DMA, but it would've been at 10G. The parser's backpressure test had been passing on that bubble, so it got a 4th msg to really fill the skid buffer.
- Checked: 13 deliberate breaks (old seq not dropped, overlap not skipped, overlap off by 1, length 0 not caught, tlast mid msg ignored, extra bytes read as a header, half rate, no tlast on a msg's end, parser ignoring tlast, parser eating unknown types byte by byte, parser bubble, framing error not disarming, top dropping the parser's errors), all caught, 7 by an SVA.
- Real day through the RTL with every SVA on: VALX matched the model after every packet all day at 1 msg per packet and at 50 msgs per packet (241,700 msgs either way). AAPL still stops on its known collision at msg 762. The difference from before is the top stays on what L2 has, which is the bug-17 change.
- Diagrams: labels sit on their own edge now (with a white box that cuts the line), and the deframer and parser FSMs have DROP and SKIP_MSG.

### log-79: Latency from the msg that fired, and a book that clears itself (2026-12-20)
- Latency (bug-23): timestamps ride with the data (`tuser` is the AXI-Stream sideband for exactly this) instead of a separate tracker in top. A separate tracker would have to know which msgs the parser drops and which ones the book is on, which is the same logic again in a second place. Riding with the msg, the stamp can't belong to the wrong msg. `msg_t` grew to 544b (2 new 32b fields at the top, so every old field kept its bit position).
- The fire latency is still 8 cycles (33 ns at 240 MHz) from the trigger msg's last byte to the fire. It goes up when the trigger has to wait behind a slow msg (a 500-tick WALK in the test), which is the real number now instead of being hidden.
- 32b cycle counters wrap every ~18 s at 240 MHz. The subtraction still gives the right latency across a wrap, and the SVA comparing the 2 stamps is written as distances back from now for the same reason.
- CLEAR (bug-24): 1 address a cycle is the simplest thing that works. The buckets and both ladders are 1024 deep, so 1 index clears all 3 (an elaboration check enforces that). ~4.3 us on a symbol switch is nothing next to software reconfiguring. Faster options (a valid bit per slot cleared in 1 cycle, or a generation counter) cost LUTs on every lookup to save time on something that happens once a day.
- New SVAs: CLEAR only exits after the last address and always leaves an empty book with book_ok up, no msg is taken while clearing (including the switch cycle itself), and the fired msg's packet started before the msg ended.
- Checked: 14 deliberate breaks (reset skipping CLEAR, CLEAR missing the buckets or a ladder, stopping 1 address early, a switch not clearing, keeping book_ok or the ask top, taking a msg on the switch cycle, the parser stamping the wrong byte, the packet stamp taken on the wrong header byte, the packet stamp being the byte stamp, top reading the book's stamp a cycle late, no stamps at all, trade_signal latching the wrong stamp), all caught, 5 by an SVA. Two of them (packet stamp = byte stamp, top reading a cycle late) got through the first tests and needed new ones: a lower bound on packet latency from the DMA rate, and the msg queued behind a WALK.

### log-80: Going back over everything (2026-12-21)
- Read every module again without trusting log-75 or the SVAs, and checked the assumptions against the real day's data. That's what turned up bug-25 to 29.
- Why 'S' and not something else: R (stock directory) is how software learns the locate, so it's already gone by when the switch happens. 'O' is an hour early and 'Q' is 9:30, after 5 hours of orders. 'S' is the last thing before the 1st order. So the order for software is: read the locate from R, write it, wait for the clear, and be ready before 4:00.
- It means a mid-day start can't trade at all until there's a snapshot to build from (Nasdaq's is called GLIMPSE).
- trade_signal had an `assume` that the book is never crossed. In sim that's just a check, but a formal tool takes it as true and never tries the other case, and nothing in the book guarantees it (a book missing orders can cross). It's a condition for firing now, with an assert.
- The latency isn't 8 for everything: 8 for an add, 9 for an execute / cancel / delete (it has to read the level to get the price), 12 for a replace (both halves). All 3 are pinned in the tests.
- The timing results are from 2026-08-26. Since then the book got WALK, H/h, U and CLEAR, and the deframer got a 64b add and compare in 1 cycle, so 240 MHz isn't proven for this RTL until Vivado runs again.
- Checked: 17 deliberate breaks, 16 caught the first time. The miss was CLEAR starting partway after a switch, which came from reusing the address registers for bug-29. It has its own SVA and test now.
- Real day again with everything on, and the harness checks `book_ok` after every packet too: VALX matches all day at 1 and at 50 msgs per packet. AAPL still stops at its known collision.

### log-81: Settings change all at once (2026-12-23)
- Why not just pack the settings into 1 write: they're 145 bits and the bus is 32. 2 AXI-Lite ports don't fix it either, since the writes still land on different cycles. The copy has to happen inside the chip, where everything shares 1 clock.
- trade_signal checks the price and copies the order out on the same edge, so a commit landing on that exact cycle still sends the whole old order.
- The side moved out of REG_CONTROL into its own REG_SIDE. Arming has to be instant and the side has to wait for the commit, so they can't share a write.
- Settings read back what's in use, not what's waiting, so reading them back is a real check.
- The commit always disarms for now. Staying armed through one can come later, once a risk gate can catch a typo.
- run.py has to be the new one with this build: the old one never commits, so nothing it writes gets used.
- 11 deliberate breaks on the new logic. 1 got through at first (the side read back the staged value) and TEST4 checks every setting for that now.

### log-82: Arming can't hide a warning, and top_csr is proven (2026-12-23)
- The order for software is clear, look, arm, then read control to see if it worked. Clearing has to come before looking: anything that trips after the clear stays up and blocks the arm, so there's no gap in time where one can slip by.
- A trip in the same cycle as the clear or the arm still wins.
- A response software never takes still blocks later writes, a disarm included. Left that way: it takes broken software, and gaps, fires and framing errors disarm on their own without the bus.
- Wrote 22 rules for top_csr from the AXI-Lite spec and the register map, not from the RTL. They get checked 2 ways.
- Random (TEST15): 5 seeds of 60,000 cycles with random stalls, byte enables, trips and resets against a C++ model. It counts how often each rule's situation came up and fails if one never did. The rarest is a trip landing in the same cycle as an arm, 6 times on seed 1.
- Formal (formal/): Yosys proves all 22 by induction, so for any input and any number of cycles, not just the ones the test tried. The only assumption is a reset in the first cycle. 5 more asserts tie the model to the registers inside, since induction can otherwise start from a state that never happens.
- What it doesn't cover: timing, the clock crossings around it, or software doing things in the wrong order.
- 24 deliberate breaks. The random test catches all 24, and so do the 22 rules on their own in formal, each with a real run from reset in 8 cycles or less.
- The random reset also turned up an SVA of mine that complained when a reset cleared the settings. The check was wrong, not the RTL.

### log-83: Sessions, restart and a status snapshot (2026-12-23)
- Another session's packets get dropped instead of switching over to it automatically. 1 stray packet would wipe a good book, and switching fast doesn't help anyway, since an empty book can't trade until it sees an open or gets a snapshot (GLIMPSE).
- The compare is 1 byte at a time as the header comes in, so it adds no latency. It costs 80 flops for the stored session.
- A restart has to empty every stage on the same clock edge. If only the book got wiped, old msgs still in the parser would land in the new book after. The deframer also drops the rest of whatever packet it's in, or it'd read the middle of it as a header.
- The snapshot is the shadow registers going the other way: 1 write copies all 18 status registers on 1 edge, and reads come from the copy. In the test, reading them live gave a bid of 123.00 and an ask of 122.95, which was never the market.
- Rejected for the snapshot: freezing the rest when software reads the bid (a read shouldn't change anything), and an update counter to retry on (a busy symbol could keep it retrying).
- REG_CONTROL stays live, since a trip can't wait for a snapshot.
- Status reads 0 until the first snapshot, so run.py has to be the new one with this build.
- top_csr has 2 new rules, R23 (restart) and R24 (snapshot), and R10 and R18 changed to match. All 24 are proven.
- 31 new deliberate breaks, 30 caught the first time. The miss was a restart while the parser is backed up 3 msgs deep, and test_restart covers that now.
- Real day again: VALX matches all day at 1 and at 50 msgs per packet.

### log-84: trade_signal is proven (2026-12-23)
- 12 rules, checked by a random test against a separate C++ version (5 seeds of 200,000 cycles) and proven with Yosys for any input.
- The random test counts how often each condition was the only thing stopping a fire. If a check got dropped, that's the case that shows it.
- The order goes out at our trigger price even when the market is better. It's a limit, so Nasdaq still fills it at the better price, and if that price is gone by the time we get there it can take the next one.
- 25 new deliberate breaks. The random test missed 2. One cut the spread to 16b, and it never tried a spread that wide, so it does now. The other made the fire count wrap at 16b, which takes 65,536 fires to show up. The proof caught both.
- 1 SVA needed fixing, not the RTL: like in log-82, it looked back across a reset.

### log-85: Risk gate with no added latency (2026-12-24)
- It's the last thing before an order leaves, and it's its own module so swapping trade_signal for another algorithm can't skip it. It also checks the kill switch, halts and book_ok again, since someone else's module might not.
- First plan was a registered stage, which costs a cycle. Instead there's no register on the way out: anything slow is worked out before the order shows up (room left under the position limit, the price range), so all that's left is compares, side by side, on the way into the next module's registers. Still 8 cycles, and tb_top fails now if that ever changes.
- The price range gets registered on the same edge trade_signal decides on, so both see the same market.
- Timing isn't proven until Vivado runs. The longest path is about half as many operations as trade_signal's (6 vs 13 before mapping, from Yosys), and 1 long carry chain where that one has 2, and that one met 240 MHz. Counting orders as `count + out_fire` put a 32b add after all the compares, so it's an enable now.
- Position is worst case. Every order counts as filled until software writes the real position. Buys and sells keep their own room, since a sell that hasn't filled can't make room for a buy.
- New settings don't reset the gap or the window, or software stuck in a loop could get around them. A commit without a new position keeps counting what was already sent.
- The window is a fixed one, so 2 windows back to back can put up to twice the max close together. The min gap is what limits that.
- A blocked order disarms and saves every check it failed. Every limit is 0 after a reset, so nothing gets out until they're set.
- 1 fire per arm stays until there's an order tracker. After a fire the book still shows those shares until our own trade comes back on the feed, so it would go after them twice.
- 13 rules, proven. The proof assumes the limits only change with cfg_load, and top_csr's new R25 proves it does that.
- The first proof took 10+ minutes. It's split now: the helpers get proven first, then the rules use them, and the 1 hard bit of algebra (shares > room is the same as position + sent + shares > max) is its own line. About 35 s.
- 35 new deliberate breaks, all caught, and the proof alone rejects all 27 in the gate. A window of 0 (never ends) that quietly ended after 2^32 cycles is one only the proof could see.
- Real day again: VALX matches all day.
