# Hardware Trader (Nasdaq)
An open source Nasdaq trading system on an FPGA (Xilinx ZCU104). Market data goes in, the order book gets rebuilt in hardware, and a preloaded order fires when the book hits the thresholds software set. Every trading decision happens in the fabric.

The goal is 1 trading core with 2 ways to use it:
- **Direct:** wire to wire over 10G Ethernet, ITCH 5.0 in and OUCH out. Built so a trading firm can wire it into its own Nasdaq connection.
- **Broker:** trade Nasdaq stocks through a broker's API. For anyone with a ZCU104, a brokerage account and no way to connect to the exchange.

Neither mode is done yet. What works today is the core, from raw ITCH packets to the order firing, tested on a full real Nasdaq day. The checklist under Scope has the rest.

It decides in 8 cycles when the message is a new order (9 for an execute, cancel or delete, 12 for a replace), from its last byte reaching the core clock to the order firing. At 240 MHz, 8 cycles is 33.3 ns. The last Vivado build was in August and the RTL has grown since, so 240 MHz needs a new run.

## How it works
![datapath](docs/datapath.png)

Green wires are status (an FSM branches on them), yellow are control (an FSM drives them), black is data.

1. Packets come out of DDR4 through an AXI-DMA on a 100 MHz clock.
2. An async FIFO moves them over to the 240 MHz core clock.
3. The deframer strips the MoldUDP64 header and checks sequence numbers, so every message gets applied exactly once. A repeated packet (UDP, or A/B feeds) gets dropped, and a gap means lost messages, so it disarms. It marks the last byte of every message for the parser.
4. The parser turns ITCH bytes into 1 message struct. A message only goes through when its type's length and that boundary agree, so 1 bad byte can only cost 1 message.
5. The order book tracks every order for 1 symbol. L3 is a hash table of orders (1024 buckets, 4 wide, all 4 checked at once). L2 is a price ladder per side, indexed by tick. L1 is the best bid and ask.
6. trade_signal fires the preloaded order when price, size and spread are all good and nothing says stop.
7. top_csr is the register file the ARM cores read and write.

## When it won't fire
Anything uncertain counts as a no:
- The symbol isn't confirmed trading: no Stock Trading Action (H) saying 'T' yet, or it's halted market-wide (H) or on Nasdaq itself (Operational Halt, h).
- There was a sequence gap, or a packet or message whose framing broke. Software has to clear the warning and re-arm. It can't arm while one is up, so it can't miss one.
- The book isn't whole. Either it wasn't there for the day's open (System Event 'S'), so it's missing orders, or it lost one since (an unknown order, a full bucket, or a price the ladder can't hold).
- The bid is at or above the ask, which means the book is wrong.
- Software switched to another stock. That wipes the book and disarms, since the trigger price was for the old one.
- Software just changed the settings. New ones wait until a commit puts them all in use at once, and the commit disarms so they can be checked first.
- It already fired. Every fire disarms until software clears it and re-arms, until there's a real risk gate.

## FSMs

### moldudp_deframer
Reads each UDP packet byte by byte, checks its sequence number, and hands every ITCH message inside it to the parser.

![moldudp_deframer FSM](docs/deframer_fsm.png)

- Every arc also needs `tvalid & tready`, and `!tlast` unless it says `tlast`.
- Dashed arc: the packet ended somewhere it shouldn't, so flag a frame error and start fresh on the next one.
- `behind`: the packet is older than the one we expect.
- `old`: we've already seen everything in it.
- `header_only`: a packet with no messages (a heartbeat).
- `gap check`: if messages were skipped, count the gap and disarm.
- `msg done`: that's 1 more message we have, so expect the next one.

### itch_parser
Reads a message's type byte, fills in its fields one byte at a time, and hands the finished message to the book.

![itch_parser FSM](docs/parser_fsm.png)

- Every arc also needs `tvalid & tready`.
- `msg_length(tdata)`: how long that type of message is (0 = not a real type).
- A message only goes to the book if its length and `tlast` line up. If not, `msg_error` disarms.

### order_book
Applies each message to the book (add, execute, delete, replace) and finds the new best bid and ask.

![order_book FSM](docs/order_book_fsm.png)

- `accept`: a message for our stock just came in (`msg`).
- `MSG_SYS`: a System Event. 'S' comes right before the day's first order.
- `ladder`: the price levels on the order's side (bids or asks).
- `top_leaving`: the best price just emptied, so WALK looks for the next one.
- `walk_done`: WALK found it, or checked every price.
- A replace runs twice: delete the old order, then add the new one (`rpl_pending`).
- Dashed arc: switching stocks wipes the book.

## Testing
- A Verilator testbench per module, plus one end to end from raw packets to a fired order.
- A C++ reference model of the book, built differently on purpose so they can't share a bug. It gets checked against the RTL after every message on random streams and on a full real Nasdaq day.
- Formal proof of top_csr: 22 rules that hold for any input, not just the ones a test tried (formal/).
- SVAs for the rules that should never break (AXI handshakes, no crossed book, never firing when blocked).
- Every bug fix starts with a test that fails on the old RTL, and then I break the fix on purpose to make sure the test catches it.

## Scope
Done:
- [x] MoldUDP64 deframer with sequence gap detection
- [x] ITCH 5.0 parser, all 23 message types (7 change the book, H/h gate trading, the rest get skipped)
- [x] Three-level order book in LUTRAM
- [x] Trade signal with a preloaded order and a kill switch
- [x] Halt gating (H/h) and gap handling, fail closed
- [x] Book fails closed after losing an order, and 1 fire per arm
- [x] Golden reference model and randomized regression
- [x] SVAs on every module
- [x] Reference model over a full real Nasdaq day
- [x] Running on ZCU104 over AXI-DMA
- [x] Replay a real Nasdaq day through the RTL in Verilator
- [x] Multi-symbol sizing on a real day (symbols x levels x spare slots vs on-chip memory and DRAM traffic)
- [x] Deframer and parser hardening (drop old or duplicate packets, full rate, resync on every msg boundary)
- [x] Latency measured from the message that fired, and the book wipes itself on reset or a symbol switch
- [x] Only trades on a book that's been there since the open
- [x] Settings that change all at once, so it can't fire on half of a new order
- [x] top_csr proven with formal: AXI-Lite handshakes, settings, arming

Core:
- [ ] New Vivado build of the current RTL (the last one is from August)
- [ ] Formal proofs of the other modules (Yosys, or JasperGold for the big ones)
- [ ] Half-penny prices (an SEC rule for Nov 2027). For now one just stops the book from trading

Orders:
- [ ] Risk gate every order has to pass (size, price, orders per second, kill switch)
- [ ] OUCH encoder and order tracker

Broker mode:
- [ ] broker.sv: takes the best bid and ask from software and skips straight to trade_signal, with its own stale quote and halt checks
- [ ] Software that connects it to a broker's API, paper trading first

Direct mode:
- [ ] 10G Ethernet: ITCH over UDP in, OUCH over TCP out (SoupBinTCP login and heartbeats), same core as the DMA replay rig
- [ ] Feed recovery: use both the A and B feeds, ask for lost messages again, and rebuild the book mid-day from a snapshot (GLIMPSE)
- [ ] Board parts in their own wrapper, so the core can move to another card
- [ ] Exchange simulator on a PC (tcpreplay for the ITCH day, an OUCH matching engine for acks and fills) so the whole loop runs over a real cable
- [ ] Wire-to-wire latency, measured on that cable

Scale:
- [ ] L3 into URAM and a bigger ladder (a real day peaks at 37,068 orders and 4,227 levels a side in one symbol)
- [ ] Multi-symbol: the busiest 100 symbols, top 25 levels each on chip, the rest in DRAM
- [ ] Scatter-gather DMA for a real throughput number
- [ ] ASIC flow with Genus/Innovus to find PPA in SRAM instead of LUTRAM

## Running it
Needs Verilator 5 and Vivado 2024.1. Every testbench has its build command at the top, e.g. end to end:
```
bash scripts/lint.sh
rm -rf obj_dir && verilator --cc --exe --build -j 0 --assert +define+SIM --top-module top rtl/msg_pkg.sv rtl/skid_buffer.sv rtl/async_fifo.sv rtl/moldudp_deframer.sv rtl/itch_parser.sv rtl/order_book.sv rtl/trade_signal.sv rtl/top_csr.sv rtl/top.sv tb/tb_top.cpp && ./obj_dir/Vtop
bash scripts/synth.sh && bash scripts/impl.sh
```
The block design needs fpga/constraints/tick2trade_bd.xdc added by hand, since create_bd.tcl doesn't carry it (without it there's no CDC constraint). Board setup is in sw/README.md. Design choices are in build_logs/journal.md and bugs in build_logs/bugs.md.

## Layout
- rtl/ is the design, one module per file.
- tb/ has the testbenches and the reference model, and tb/replay/ runs real Nasdaq days.
- formal/ has the proofs. `pip install yowasp-yosys`, then `python3 formal/prove.py`.
- fpga/ has constraints and the Vivado scripts.
- sw/ is the board side (PYNQ driver, packet generator).
- docs/ is the diagrams.

## License
Apache 2.0, see LICENSE. Copyright 2026 Nethaka Haldo.
