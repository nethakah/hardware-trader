**RTL:** SystemVerilog, AXI4-Stream, AXI4-Lite, AXI-DMA, CDC\
**Protocols:** Nasdaq TotalView-ITCH 5.0, MoldUDP64\
**Verification:** Verilator, C++, SystemVerilog Assertions, Yosys (formal)\
**FPGA:** Xilinx ZCU104 (Zynq UltraScale+), Vivado, PYNQ, Python

An open source Nasdaq trading system on an FPGA. It reads the exchange's raw market data, keeps the order book in hardware, and fires an order the moment the price is right. The CPU sets it up and watches, but it's never in the trading path.

It takes **8 clock cycles** to decide on a new order, from its last byte to our order firing (9 for an execute, cancel or delete, 12 for a replace). That's 33 ns at 240 MHz. The cycles are measured in simulation, and the 240 MHz still needs a new Vivado build, since the last one is from August.

![datapath](docs/datapath.png)

The goal is a system anyone can use, in 2 ways:
- **Direct:** a trading firm wires it into its own Nasdaq connection, ITCH in and OUCH out over 10G Ethernet.
- **Broker:** anyone with a ZCU104 and a brokerage account trades Nasdaq stocks through the broker's API.

Neither one is done yet. What works today is the core in the picture, checked against a full real Nasdaq day. The [roadmap](#roadmap) has the rest.

## How it works
1. **async_fifo** moves packet bytes from the 100 MHz DMA clock to the 240 MHz core clock.
2. **moldudp_deframer** takes the MoldUDP64 header off and checks the sequence numbers. Repeats get dropped, and missing messages stop trading.
3. **itch_parser** turns the bytes into messages. One with the wrong length never gets through.
4. **order_book** tracks every order for 1 stock, the total at each price, and the best bid and ask.
5. **trade_signal** fires a preloaded order when the price, size and spread are all good.
6. **top_csr** is how software changes settings, arms it, and reads what's going on.

The deframer, parser and book are state machines. They're drawn out in [docs](docs/README.md).

## When it won't fire
Anything uncertain counts as a no:
- The stock is halted, or hasn't been confirmed as trading yet.
- Messages got lost or came in broken, or the feed restarted. It can't be armed again until software clears the warning, so software can't miss one.
- The book might be wrong: it wasn't there for the open, it lost an order, or the bid is at or above the ask.
- Software just switched stocks or changed a setting. New settings all land on the same clock edge, and it has to be armed again after.
- It already fired. It's 1 order per arm until there's a risk gate.

## Testing
- Every stage has its own testbench, and there's one that runs raw packets all the way to a fired order.
- The book gets compared to a C++ model after every message, on random streams and on a real Nasdaq day.
- top_csr is formally proven: 24 rules that hold for any input, not just the ones a test tried.
- Every bug gets a test that fails first. Then I break the design on purpose to make sure something catches it.

The bugs and how they hid are in [bugs.md](build_logs/bugs.md), and the reasons behind the design are in [journal.md](build_logs/journal.md).

### Quickstart
You need Verilator 5.

1. Run the whole pipeline, from packets to the order:
    ```
    verilator --cc --exe --build -j 0 --assert +define+SIM --top-module top rtl/msg_pkg.sv rtl/skid_buffer.sv rtl/async_fifo.sv rtl/moldudp_deframer.sv rtl/itch_parser.sv rtl/order_book.sv rtl/trade_signal.sv rtl/top_csr.sv rtl/top.sv tb/tb_top.cpp && ./obj_dir/Vtop
    ```
    The other testbenches have their command at the top of the file.

2. Run the proof:
    ```
    pip install yowasp-yosys
    python3 formal/prove.py
    ```

3. (Optional) Replay a real day. Get one from [Nasdaq](https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/), then follow the top of `tb/replay/replay_rtl.cpp`.

4. (Optional) Build it for the ZCU104 with Vivado 2024.1:
    ```
    bash scripts/synth.sh && bash scripts/impl.sh
    ```
    Add `fpga/constraints/tick2trade_bd.xdc` to the block design by hand, or the clock crossing has no constraint. Running it on the board is in [sw](sw/README.md).

## Roadmap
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
- [x] Packets from another session never mix into the book, and software can restart on the new one
- [x] Status snapshot, so software reads the whole book from the same moment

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

## License
Apache 2.0. Copyright 2026 Nethaka Haldo.
