An open source Nasdaq trading system on an FPGA (Xilinx ZCU104), written in SystemVerilog. Raw market data goes in, the order book gets built in hardware, and an order fires when the price is right. Software sets it up and watches, but it's never in the trading path.

It decides in 33 ns, measured on the board with v1.0.0. That's 8 clock cycles at 240 MHz, from the last byte of a new order to ours firing.

What works today is the core below. On a real Nasdaq day it matched our software model on every message for VALX, 241,700 of them. The book is still small, so about half of all stocks fit for a full day, and busy ones like AAPL don't yet. When it runs out of room, it stops trading.

The goal is everything around a trading algorithm, so the only thing you bring is your own. A trading firm could wire it into the exchange, and everyone else could trade through a broker.

![datapath](docs/datapath.png)

1. async_fifo moves packets from the DMA clock to the core clock.
2. moldudp_deframer takes the packet header off and checks that no messages are missing.
3. itch_parser turns the bytes into messages.
4. order_book keeps every order for 1 stock and works out the best bid and ask.
5. trade_signal fires the order when the price, size and spread are all good.
6. risk_gate checks the order is safe to send: its size, its price, our position, and how fast we're sending. It adds 0 cycles.
7. top_csr holds the settings and status that software reads and writes.

If anything looks wrong, it doesn't trade. That covers lost or broken messages, a halted stock, a book that might be missing orders, settings that just changed, and any order past the risk limits. Software has to clear the problem and arm it again.

## Results
From v1.0.0, built with Vivado 2024.1 and run on the ZCU104.

| | |
| :-- | :-- |
| Latency | 33 ns (8 cycles) |
| Clock | 240 MHz, with 0.133 ns to spare |
| LUTs | 21,534 (9.35%) |
| Registers | 5,070 (1.10%) |
| Block RAM | 1 |
| DSPs | 0 |

It ran 20,000 random messages on the board and the book matched the model. The design has grown since then. It's still 8 cycles in simulation, and the rest gets updated with the next Vivado build. The full reports are in [fpga/results](fpga/results).

## FSMs

![moldudp_deframer FSM](docs/deframer_fsm.png)

- Every arc also needs `tvalid & tready`, and `!tlast` unless it says `tlast`.
- `behind`: the packet starts before the message we need next. `old`: we already have everything in it.
- `header_only`: a packet with no messages in it.
- `gap check`: if messages were skipped, count them and disarm.
- Not drawn: a packet from another session goes to DROP, and a restart from software starts over on the next packet.

![itch_parser FSM](docs/parser_fsm.png)

- Every arc also needs `tvalid & tready`.
- `msg_length(tdata)`: how long that type of message is, 0 if it isn't a real type.

![order_book FSM](docs/order_book_fsm.png)

- `accept`: a message for our stock came in.
- `top_leaving`: the best price just emptied, so WALK looks for the next one.
- A replace runs twice: delete the old order, then add the new one.
- Dashed arc: switching stocks wipes the book. A restart does too.

## Running it
You need Verilator 5. This runs the whole pipeline, and the other testbenches have their command at the top of the file.
```
verilator --cc --exe --build -j 0 --assert +define+SIM --top-module top rtl/msg_pkg.sv rtl/skid_buffer.sv rtl/async_fifo.sv rtl/moldudp_deframer.sv rtl/itch_parser.sv rtl/order_book.sv rtl/trade_signal.sv rtl/risk_gate.sv rtl/top_csr.sv rtl/top.sv tb/tb_top.cpp && ./obj_dir/Vtop
```

The formal proofs of top_csr, trade_signal and risk_gate:
```
pip install yowasp-yosys
python3 formal/prove.py
```

The build for the board, with Vivado 2024.1 (add `fpga/constraints/tick2trade_bd.xdc` to the block design by hand):
```
bash scripts/synth.sh && bash scripts/impl.sh
```

Running it on the board is in [sw](sw/README.md), and replaying a real day is at the top of `tb/replay/replay_rtl.cpp`. Every bug and design choice is written down in [build_logs](build_logs).

## Roadmap
Done:
- [x] MoldUDP64 deframer (gaps, repeats, broken packets, new sessions)
- [x] ITCH 5.0 parser, all 23 message types
- [x] Three-level order book in LUTRAM
- [x] Trade signal with a preloaded order and a kill switch
- [x] Trading halts
- [x] Stops trading if the book lost an order or wasn't there for the open
- [x] 1 fire per arm
- [x] Settings that change all at once
- [x] Status snapshot
- [x] Latency measured from the message that fired
- [x] C++ reference model and random testing
- [x] SVAs on every module
- [x] Risk gate
- [x] Formal proofs of top_csr, trade_signal and risk_gate
- [x] Full real Nasdaq day through the model, and VALX's day through the RTL in Verilator
- [x] Running on the ZCU104 over AXI-DMA
- [x] Multi-symbol sizing on a real day

Core:
- [ ] New Vivado build
- [ ] Formal proofs of the other modules
- [ ] Half-penny prices (an SEC rule for Nov 2027)

Orders:
- [ ] OUCH encoder and order tracker

Broker mode:
- [ ] broker.sv, which takes the best bid and ask from software
- [ ] Software that connects it to a broker, paper trading first

Direct mode:
- [ ] 10G Ethernet, ITCH in and OUCH out
- [ ] Feed recovery (A/B feeds, re-requests, GLIMPSE)
- [ ] Board parts in their own wrapper, so the core can move to another card
- [ ] Exchange simulator on a PC
- [ ] Wire-to-wire latency on a real cable

Scale:
- [ ] Bigger book in URAM
- [ ] 100 symbols, with the top levels on chip and the rest in DRAM
- [ ] Scatter-gather DMA
- [ ] ASIC flow in Genus/Innovus

## License
Apache 2.0. Copyright 2026 Nethaka Haldo.
