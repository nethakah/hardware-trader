# Bug Journal
Linting: `verilator --lint-only -Wall --top-module modulename rtl/msg_pkg.sv rtl/modulename.sv`

---

### bug-01: Off-by-one on ITCH field offset (18 vs. 19)
- Symptom: Computed E's executed shares starting at offset 18.
- Cause: Reasoned from where prev field ENDED rather than running sums; the order reference number starts at 11 and is 8 bytes, so `[11-18]` are occupied and the next field starts at 11+8=19.
- Fix: 18 -> 19

### bug-02: Verilator reference to msg_t
- Symptom: Verilator --lint-only -Wall rtl/*.sv errored at itch_parser.sv
- Cause: Shell expands rtl/*.sv alphabetically, and we need to compile the packages (msg_pkg.sv) before the files using them in SV since SV uses import as a TEXT COPY AND PASTE!
- Fix: Compile packages first.

### bug-03: Output fields above `shares` read as `expected << 1`
- Symptom: On the first parser test dump of all 12 words of `m_axis_tdata`, words 2-5 were fine, but words 6-11 were ALL wrong. 
- Cause: Fields land on a 32-bit boundary, and I noticed every field was exactly `<< 1`, not anything more scrambled than that.
- Fix: `is_buy` must be declared at the right point in the packed struct, beside msg_type in the top word, where `rsvd0` has space to absorb it. 

### bug-04: Messages destroyed in downstream stall
- Symptom: Backpressure test was losing 1/3 messages; `s_axis_tready` didn't drop and `m_axis_tvalid` sat high from byte 37-77 while the FSM kept consuming.
- Cause: `s_axis_tready = !(fsm_tvalid && !fsm_tready)` stalled when skid buffer was full, but the skid holds 2 slots so we were still reporting ready with 1 message, so the FSM completed a 2nd message and overwrote `fsm_tdata` without transferring the first message.
- Fix: `s_axis_tready = !fsm_tvalid` so we stall on our own pending output rather than the remaining capacity. Unfortunately this costs ~1 cycle per msg but does buy the guarantee we need for AXI.
- Notes for me: producer SHOULD NOT overwrite data it already asserted valid!!!

### bug-05: TB blind to cycles inside stalled push
- Symptom: After bug-04, tests that used to work started all failing. Like randomized tests ALL failed.
- Cause: Before bug-04 fix, `push_byte` was 1 cycle precisely, so we'd check after push_byte returned on every cycle, but now that the parser was properly stalling, `push_byte` looped internally so messages emitted during stall cycles became "invisisble" in a sense to the outside (since `m_axis_tvalid` is HI for 1 cycle).
- Fix: Check `m_axis_tvalid && m_axis_tready` inside retry loop (in `feed_byte` and inline in tests) and a per-byte guard.
- Notes for me: if you write a helper that consumes a variable amount of cycles, it HAS TO CHECK ALL OF THEM because the caller cannot.

### bug-06: Parser consuming bytes while not ready for them
- Symptom: 100k random msgs failed with 224 msgs missing and weird ASCII spaces in the timestamps and ticker fragments in `locate`. Fixed tests did mostly pass though.
- Cause: FSM was gated on `if (s_axis_tvalid)`. But from bug-04, we got that `s_axis_tready = !fsm_tvalid` so the parser was telling upstream that its not ready while its own FSM was consuming bytes regardless. The TB failed because it was holding the bytes correctly and re-sending so the FSM was consuming the same type bytes TWICE and the rest of the message was shifting as a result.
- Fix: `if (s_axis_tvalid && s_axis_tready)` so a transfer happens when both are HI.
- Notes for me: in this case, seeing ASCII in the numeric field was a clear indicator that the parser was somehow misaligned rather than a bigger error like extracting wrong, so look at boundaries in cases like this.

### bug-07: Ask-side rescan
- Symptom: Completely lifecycle test (#11) outputted the ask at 1230500 with 400 shares after that level was executed, even though it should've moved to 1231000 with 500 shares. Bid-side tests passed fine.
- Cause: Rescan checked curr_price == top_bid_price only.
- Fix: Need symmetric logic for symmetric tests. 

### bug-08: Testbench state leaking
- Symptom: 16 fails when running TB for the order_book. Test #4 pushed one 500-share order and got 1500, which I noticed was test2's 500 + test3's 500 + test4's 500, which all aggregated into one level but between tests.
- Cause: memory is not reset in the RTL; reset() asserts on the rst_n port, which clears the FSM and counters and registers for the top of the book, but it DOESN'T CLEAR book_mem or bid_levels or ask_levels (these are not reset in the RTL as per log-12, resetting memory is a waste of area and messes with BRAM inferencing).
- Fix: use a fresh Vorder_book on every test.
- Notes for me: not an RTL bug, and I didn't see anything like this in the other testbenches because their states did not survive reset AND get read. Here they do, so that's a problem to be reusing the same "dut" then calling all the test functions on it.

### bug-09: SVA assumed book_valid led price change
- Symptom: `!$stable(best_bid_price) |-> $past(book_valid)` fired immediately in order book. 
- Cause: book_valid and top_bid_price assigned on same edge in UPDATE state so they both are visible together, so we don't need to do $past (looks at the cycle before that). 
- Fix: drop $past.
- Notes for me: Couple of bugs like this, make sure asserts in SV are correct in terms of timing!!!

### bug-10: Testbench sampled fire pulse 1 cycle late
- Symptom: In trade_signal tb 7 failures on testing which were that it didn't fire when it should, but TEST9 showed fire_count=1 so RTL was definitely firing.
- Cause: market_update() ticked twice before evaluating order_fire, so first tick FSM saw book_valid and scheduled order_fire <= 1 but second tick makes it visible AND schedules it back to 0 so by the time we read, the pulse was gone.
- Fix: eval() instead of tick() on that line, so we recompute outputs without advancing time.
- Notes for me: you need to sample 1-cycle pulses on the cycle (like bug-05) it's high and you have to read it before the advance on the clock.

### bug-11: set_property fails silently on bad site name
- Symptom: added HD.CLK_SRC to fix empty timing summary.
- Cause: Didn't check for real sites on this device; vivado accepted a nonexistent one and ran normally.
- Fix: real sites findable via `get_sites -filter {SITE_TYPE =~ *BUFG*}`.

### bug-12: default_nettype
- Symptom: full design linted and verified in Verilator, but Vivado failing at elaboration: "net type must be explicitly specified for 'clk' when default_nettype is none."
- Cause: `logic` is a data type not a net type. We put default net type to `none` and Vivado doesn't accept it; outputs were fine but not the input declarations.
- Fix: removed the directive. I think we could also do `input wire` but things were fine without the default net type (it just would make errors look a bit cleaner), so I removed it. 

### bug-13: Order prices corrupted in hardware
- Symptom: `best_bid_price` and `best_ask_price` wrong on board. Sent 0x01020304 and read back 0x01010301 and then 0x01010201 on the run after that meaning different values each run. The other fields were fine.
- Tried Verilator again with some back-to-back edits to make sure we weren't missing cases, and it still passed with identical bytes under the identical scenario. Which I confirmed via a hex dump.
- Realized the actual issue to notice was the variance between consequent runs because this wasn't detemrinistic at all - meaning Verilator can't catch it since we can't look at analog behavior or metastability in the pure software context.
- The problems:
    1. Placer was free to put q1 and q2 signals far apart, which caused wire delay that interfered with the whole point of that second flop design (to give metastability a full clock to settle).
    2. `tick2trade.xdc` has `set_clock_groups -asynchronous` but `package_ip.tcl` packages `rtl/*.sv` only. Hence the constraint file never even reached the block design, which it needs to see.
- Fixes:
    1. `(* ASYNC_REG = "TRUE" *)` on all 4 gray pointer synchronizing registers which makes the placer keep each q1/q2 pair together in 1 slice.
    2. Split constraints up. Kept `tick2trade.xdc` with `create_clock` for the out-of-context (vivado synthesis) runs, and then added `tick2trade_bd.xdc` for the block design which simply sets `set_clock_groups -asynchronous`.
- Verified this result works by rewriring block design so both of the clocks are coming from pl_clk0 and then ran it 3 times - all of which returned exactly what it should. 
- Big thing to remember here is Verilator doesn't catch stuff like this.

### bug-14: Sampled outputs before eval() instead of after
- Symptom: I'd just rewrote `push_packet()` to hodl `tvalid` across the whole packet and it broke some tests.
- Cause: The helper functions checked handshake signals before calling tick(), but we know tick() advances sim_time and calls eval() so doing that handshake-check first means we read the previous time step and dma/core_rising() test the old sim_time.
- Fix: tick(), then sample. For `push_packet`, `axi_write`, `axi_read`.

### bug-15: Parser dropping ITCH messages during book backpressure
- Symptom: once I got to the hardware and comparing with the reference model, everything was working fine except `miss_count` which disagreed with the model. 
- Cause: `itch_parser.sv` was clearing `fsm_tvalid` unconditionally every cycle, but it needed to only clear when skid buffer accepted. It was confusing because I tried to implement that fix beforehand when I had issues but it was put in the reset branch. Somehow that worked for whatever bug I had previously, but now it's clear it should be in the `else` branch.
- In hindsight, I suppose the book state still matched because dropping an added order whose order is later deleted doesn't alter the book, just adds to `miss_count`.
- I thought SVA would catch this to be honest but the stability assertion was on `m_axis_tvalid` for the skid buffer's output while the drop happened on the input (`fsm_tvalid`).
- Fix: clear only on `if (fsm_tvalid && fsm_tready)`.
### bug-16: MoldUDP64 heartbeats would break framing
- Symptom: none yet, found it while drawing the deframer FSM for the README. READ_COUNT had 1 way out, to READ_LEN, whatever the count was.
- Cause: a heartbeat is a header with count 0 (sent while the feed is quiet) and end of session is a header with count 0xFFFF, and neither has msgs behind it. The deframer would read the next packet's session bytes as a msg length ('SS' = 21,331 bytes) and pass all of it to the parser as ITCH. The DMA replay files never had heartbeats, so nothing caught it.
- Fix: count 0 or 0xFFFF goes straight back to READ_SESSION and moves the expected seq by 0. A packet that says it has msgs but ends at its header flags `packet_error` and resyncs on the next packet.
- 5 new tests, and they failed on the old RTL first: heartbeat between packets, a heartbeat showing a gap, end of session, a truncated header followed by a good packet, and a heartbeat with extra bytes.

### bug-17: The book failed open after losing an order
- Symptom: none on the real-day replays, found in a full RTL review. An add whose ladder slot already had another price ($10.24 apart) still moved the top of book, but L2 never got the level. When that order got deleted the book couldn't find its level, so the top stayed on a price nobody was offering anymore, and the next unrelated update published it. Misses and overflows had the same problem in a quieter way: the book is missing an order from then on, and nothing stopped trading on it.
- An existing SVA (`ask changed w/o book update`) was already the tell: it fires on the collided add, since the top moved without a publish. No test had built that exact sequence.
- Fix: a sticky `book_ok` in the book that drops on the first miss, overflow or collision and only comes back on reset (the lost order never comes back, so the book can't heal itself). trade_signal treats it as a hard no like a halt, and it's bit 10 of the symbol state register. A collided add also doesn't move the top anymore, so the top only ever comes from a level L2 has.
- New tests failed on the old RTL first: the book unit test (miss, U on an unknown ref, overflow, collision each drop it, normal msgs and other symbols don't, reset brings it back, a better collided bid doesn't move the top), trade_signal blocks on it, the CSR bit, and end to end (after a collision or a miss, a real ask at our trigger doesn't fire; the old RTL fired on both).
- 7 deliberate breaks each failed at least one test.

### bug-18: The async FIFO's clock crossing had no skew limit
- Symptom: none seen, found in the review. Both XDCs used `set_clock_groups -asynchronous` (the bug-13 fix), which drops timing on every path between the 2 clocks, including the gray pointer bits. The router could then put any amount of skew between the bits of 1 pointer, and a sync that samples mid-change can see a mix of 2 pointer values, which a gray code is supposed to make impossible. The FIFO RAM's read path into the core domain was unconstrained too.
- Fix: scoped constraints on just the FIFO instead of clock groups (clock groups beat `set_max_delay`, so they can't stay): `set_max_delay -datapath_only` and `set_bus_skew` of 1 fast period on both gray pointer syncs, and `set_max_delay -datapath_only` on the RAM read (a slot is only read 2+ core cycles after its write). `impl.tcl` writes `report_cdc` and `report_bus_skew` now.
- Also: a DEPTH that isn't a power of 2 (or under 4) now fails elaboration, since the gray wrap breaks otherwise. `lint.sh` checks that DEPTH=12 is rejected (it built fine before).

### bug-19: trade_signal kept re-sending the same order
- Symptom: none in the tests (they armed, fired once and checked), found in the review. trade_signal was level-triggered: it fired on every `book_valid` while the conditions held, so with the ask sitting at our trigger, every unrelated update (a new bid somewhere) sent another copy of the same order at liquidity the first one already went after. On a busy symbol that's thousands a second.
- Fix: one-shot. A fire disarms in top_csr (bit 3 of the control register says a fire did it) and software re-arms, same path as a gap. The CSR's disarm lands a cycle after the fire, so trade_signal also blocks a fire right behind a fire. A fire in the same cycle as a re-arm still disarms.
- New tests failed on the old RTL first: 2 back to back updates (the old RTL tripped the `order_fire held for >1 cycle` SVA), the CSR disarm / bit / re-arm / same-cycle cases, and end to end (2 unrelated bids after a fire sent 2 more orders on the old RTL). TEST7 re-arms after its first fire now.
- 5 deliberate breaks each failed at least one test.

### bug-20: The book published the old top for a cycle when the top level emptied
- Symptom: none in the tests, caught the moment a new SVA went in ("every published top is a real level in L2"). It failed on TEST6, a plain full execute of the top bid.
- Cause: when an E/D/X empties the top level and the side has more, UPDATE pulsed `book_valid` before WALK found the new top, so for 1 cycle the published top was the level that just left (with its old shares). trade_signal acts on every pulse. The real race: armed to sell into a 123.00 bid, someone else's execution takes the whole level, and we fire into a bid that's already gone. Tests checked the top after the msg finished, never what got published in between.
- Fix: UPDATE doesn't publish when the top level is leaving and the side has more (`top_leaving`). WALK / RESCAN publish once with the new top. A side losing its last level still publishes right away, since empty is known.
- New tests failed on the old RTL first: 1 publish per msg when the top bid / top ask empties, including one far enough out to fall back to RESCAN (the old RTL published twice), and end to end the sell into the emptied 123.00 bid (the old RTL fired).

### bug-21: A repeated packet was applied to the book twice
- Symptom: none on the DMA replays (they never repeat), found in the review. UDP can deliver a packet twice or out of order, and with A/B feeds every packet arrives twice on purpose. A packet with a seq behind expected went through the gap check as `seq - expected`, which wraps to ~4 billion, flagged a gap, moved expected backwards, and sent its msgs to the book again. A repeated add means a duplicate order.
- Fix: a packet behind expected is a repeat. If nothing in it is past expected it's dropped (counted in `dup_count`, not a gap), and if it runs past expected the msgs already applied get walked but not passed on. Only a packet ahead of expected is a gap. An old heartbeat says nothing new and gets ignored.
- New tests failed on the old RTL first: an exact repeat, an older packet arriving late, a partial overlap, a stale heartbeat (it tripped the existing `gap_count decremented` SVA), and end to end an A/B pair leaving 500 shares at the bid, not 1000.

### bug-22: A broken packet could cost every msg after it, and nobody would know
- Symptom: none on the DMA replays, found in the review. The parser framed msgs only from its own length table and never saw MoldUDP's boundaries, so 1 bad byte (or 1 msg whose MoldUDP length disagreed with its ITCH type) threw it off until it happened to land on a type byte. Only the header resynced on a packet's tlast, a msg length of 0 swallowed the next 65,535 bytes, and bytes after a packet's last msg got read as the next header. A truncated packet also loses msgs with no sequence gap to show it, since the next packet's seq lines up.
- Fix: the deframer sends tlast on the last byte of every msg and resyncs on a packet's tlast from any state (with a DROP state for the rest of a packet it can't trust). The parser only lets a msg through when its type's length and tlast land on the same byte, and drops anything else at its tlast. Every framing error pulses a disarm (bit 4 of the control register), and `msg_error_count` is readable.
- New tests failed on the old RTL first: length 0, a packet cut off mid msg, extra bytes after the last msg, a packet that ends inside its header, tlast on every msg; an unknown type with a valid D inside it (the old parser pulled a fake D out), a msg cut short (it swallowed the next D), a msg longer than its type (it swallowed the next E); and end to end, a truncated packet and a bad msg both disarm.

### bug-23: The latency timers measured from whatever byte came in last
- Symptom: none in the tests (they only ever fired on a packet's last msg), found in the review. Fire latency was `now - the most recent byte into the deframer`, and packet latency was from the first byte of the most recent packet. Any bytes after the trigger msg (the rest of its packet, or the next packet) moved the start forward, so both read low, and lower the busier the feed.
- Fix: every byte gets stamped with the core cycle it arrived (`tuser` on the deframer's input). The deframer adds the cycle its packet started, the parser keeps both from the msg's last byte in `msg_t`, the book shows the stamps of the msg it's publishing, and trade_signal latches them on a fire. The timers subtract from those, not from the newest byte.
- New tests failed on the old RTL first: the same fire latency with a 50B msg after the trigger in its packet (old: 2 cycles instead of 8), the same packet latency with the next packet right behind (old: 6 instead of 154), and the same latency with the next book msg already waiting when the trigger publishes (the book takes it the same cycle, so reading the book's stamp a cycle late gets the wrong msg). The decision latency is pinned at 8 cycles in the tests now, so a latency change shows up as a failure.

### bug-24: A reset or symbol switch didn't clear the book's memories
- Symptom: none on the board (run.py reloads the bitstream every run), found in the review. A reset only resets registers: the buckets and both ladders kept every old order and level, while the level counts and the top went back to empty. A delete for an old order then found it (the old RTL tripped the level count SVA, it went below 0), and a new order at an old price got added on top of the old level's shares. A symbol switch was worse: the new symbol's book started with the old symbol's orders in it.
- Fix: a CLEAR state that writes 0 to every bucket and ladder slot, 1 address a cycle (1024 cycles, ~4.3 us at 240 MHz). It runs out of reset and on every `cfg_stock_locate` change, with tready low the whole time so nothing upstream gets lost. A switch also resets the counts, the top and `book_ok` (a new symbol's book hasn't lost anything). Software waits for bit 11 of SYMBOL_STATE (book clearing) to drop before sending data.
- New tests failed on the old RTL first: after a reset, a delete for an old order is a miss and a new order at its price starts a fresh level; after a switch to symbol 2 the top is only symbol 2's, and deleting symbol 2's only bid doesn't bring symbol 1's back.

### bug-25: A book that started mid-day could trade
- Symptom: none in the tests, found going back over everything. After a symbol switch or a late start, the book has none of the orders from earlier in the day, but `book_ok` said 1. I was counting on the H 'T' to block that (it's normally only sent before the open), but one also comes whenever a halt lifts: 33 of them on 17 symbols on 12/30/2019. So the top could be made of just the orders since then, and we'd fire on it.
- Cause: `book_ok` meant "hasn't lost anything since it was cleared", and bug-24's fix even set it back to 1 on a switch.
- Fix: the book also has to have seen the System Event 'S' since it was last empty (`book_from_open`). It goes out at 4:00:00 right before the day's 1st order (checked on the real day: 0 book msgs before it). The parser passes S through now, and SYMBOL_STATE bit 12 shows it.

### bug-26: Switching symbols left the old trigger armed
- Symptom: none in the tests, found going back over everything. Armed to buy at 123.05, software switches symbols, and the new symbol gets bought at anything up to 123.05.
- Fix: changing `cfg_stock_locate` disarms (writing the same one doesn't).

### bug-27: Msgs a cut packet lost got counted as received
- Symptom: none in the tests. Expected seq jumped past a whole packet at its header, before its msgs came in. If the packet was cut short, the next one lined up so there was no gap, and the other feed's whole copy got dropped as a repeat. A bad count (say 5000) made the next 5000 msgs look like repeats, with nothing but `dup_count` to show for it.
- Fix: expected moves 1 msg at a time, as each one finishes. Lost msgs show up as a gap, and a 2nd copy fills them in.

### bug-28: A price between 2 pennies could publish the wrong top
- Symptom: none (0 of 140 million priced msgs on the real day were off a penny). WALK steps a penny at a time from $1 up, so it would go right past a level at 122.995 and publish 122.99, with `book_ok` still up.
- Fix: from $1 up, a price that isn't on a penny drops `book_ok`. Half pennies are the ones that could really show up (SEC Rule 612, first business day of Nov 2027), and they always have a nonzero low 2 bits, so the check is 2 bits and not a divide.

### bug-29: CLEAR gave every book memory a 2nd write address
- Symptom: none in sim, sim doesn't care. bug-24's CLEAR wrote with its own `clear_index`, so each memory had 2 write addresses. LUTRAM has 1 write port, so Vivado has to mux them (right in front of what was already the longest path, `curr_level` into the ladder) or give up on LUTRAM.
- Fix: CLEAR counts in `curr_bucket` and `curr_level` themselves, so it's 1 address per memory like before.

### bug-30: Could fire on half of a new order
- Symptom: none in the tests until I wrote one for it. Armed to buy 100 at 123.05, software writes shares = 500 on its way to 500 at 122.00, the ask hits 123.05, and 500 shares go out at the old price.
- Cause: AXI-Lite writes 1 register at a time, and every write went straight to the register trade_signal reads.
- Fix: writes land in shadow registers, and writing REG_COMMIT copies all 6 settings over on 1 clock edge. It also disarms, so software can read them back before arming.

### bug-31: Arming wiped a warning software never saw
- Symptom: none in the tests until I wrote one for it. Software looks, nothing's wrong, 8 msgs get lost, then its arm write lands. It armed and fired on a book with 8 msgs missing, and the gap bit was gone.
- Cause: arming cleared the gap, fire and framing bits, so any of them that came up between the look and the arm got wiped. Being disarmed already, there was nothing else to notice.
- Fix: it won't arm while one is up, and only software writing a 1 to that bit clears it. Clearing and arming in 1 write clears but doesn't arm, or it'd be the same bug again.

### bug-32: Byte enables were ignored
- Symptom: none, run.py always writes all 4 bytes. AXI-Lite says a byte only gets written if its `wstrb` bit is 1, so anything writing 1 or 2 bytes would've overwritten the rest of a setting with whatever was on the bus.
- Fix: settings merge byte by byte. Control, side and commit only care about bit 0, so they need byte 0.

### bug-33: A new session mixed into the old book
- Symptom: none in the tests, found checking what the deframer does with the session id (it threw it away). Every packet names its session, and a new one can number its msgs from 1 again. We dropped those as repeats until the numbers caught up to where the old session was, then took the next one like nothing happened. In the test it lost 3 msgs with no gap and no warning, and fired.
- Fix: the first packet's session gets stored, and a packet from any other one gets dropped, disarms, and sets its own warning bit. Software moves over by writing REG_RESTART, which forgets the session and wipes the book.

### bug-34: An impossible execution didn't stop trading
- Symptom: an order has 100 shares, a msg says 600 of them traded, and we deleted the order and kept going. That can't happen unless our copy of the order was already wrong, so the rest of the book can't be trusted either.
- Fix: taking more shares than an order has (execute or cancel) counts as a miss and drops `book_ok`. On the real day this never happens (0 in 268.7 million msgs), so it won't stop trading for no reason.

### bug-35: Could send an order for 0 shares
- Symptom: none in the tests, found writing the rules for trade_signal. The order size is 0 after a reset, so if software arms without setting it, the first good market fires an order for nothing.
- Fix: a size of 0 never fires.
