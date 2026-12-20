# Hardware Trader (Nasdaq)
An FPGA trading pipeline for Nasdaq TotalView-ITCH 5.0 on a Xilinx ZCU104. Market data goes in, the order book gets rebuilt in hardware, and a preloaded order fires when the book hits the thresholds software set. Software only sets those thresholds and reads counters over AXI-Lite. Every trading decision happens in the fabric.

It decides in 8 cycles at 240 MHz (33.3 ns), from the last byte of an ITCH message to the order firing. The end goal is a trading system that's formally verified, not just simulated.

## How it works
![datapath](docs/datapath.png)

Green wires are status (an FSM branches on them), yellow are control (an FSM drives them), black is data.

1. Packets come out of DDR4 through an AXI-DMA on a 100 MHz clock.
2. An async FIFO moves them over to the 240 MHz core clock.
3. The deframer strips the MoldUDP64 header and checks sequence numbers, so every message gets applied exactly once. A repeated packet (UDP, or A/B feeds) gets dropped, and a gap means lost packets, so it disarms. It marks the last byte of every message for the parser.
4. The parser turns ITCH bytes into 1 message struct. A message only goes through when its type's length and that boundary agree, so 1 bad byte can only cost 1 message.
5. The order book tracks every order for 1 symbol. L3 is a hash table of orders (1024 buckets, 4 wide, all 4 checked at once). L2 is a price ladder per side, indexed by tick. L1 is the best bid and ask.
6. trade_signal fires the preloaded order when price, size and spread are all good and nothing says stop.
7. top_csr is the register file the ARM cores read and write.

## When it won't fire
Anything uncertain counts as a no:
- The symbol isn't confirmed trading: no Stock Trading Action (H) saying 'T' yet, or it's halted market-wide (H) or on Nasdaq itself (Operational Halt, h).
- There was a sequence gap, or a packet or message whose framing broke (a truncated packet loses messages without showing a gap). Software has to look and re-arm.
- The book lost an order (a miss, a full bucket or a ladder collision). Only a reset or a symbol switch fixes that, since both wipe the book.
- It already fired. Every fire disarms until software re-arms, until there's a real risk gate.

## State machines
Each arc is `condition /` with the outputs under it, in the RTL's own signal names. Anything shortened is defined in the notes under each diagram.

![moldudp_deframer FSM](docs/deframer_fsm.png)

- tdata, tvalid, tready, tlast = the s_axis_ input (1 packet byte). Every arc needs tvalid & tready. An arc that doesn't mention tlast also needs !tlast, and a tlast with no arc for it is the dashed arc (the packet ended where it can't).
- Every byte also: READ_SEQUENCE shifts it into sequence_num, READ_COUNT into msg_count, READ_LEN into curr_msg_len. PASS_DATA sends it to the parser when skip_msgs == 0, with m_axis_tlast = curr_msg_len == 1 | tlast.
- Every exit from READ_COUNT at byte_count == 1 also does packet_count++. packet_end = sequence_num + the msg count. len_now = the full msg length on the length field's last byte.
- behind = !first_packet & sequence_num < expected_sequence (a repeat or a late packet). header_only = msg count 0 (heartbeat) or 0xFFFF (end of session).
- old = behind & (header_only | packet_end <= expected_sequence), so nothing in the packet is new. (Named here for space, not an RTL signal.)
- gap check = if !first_packet & sequence_num != expected_sequence: a gap_detected pulse (disarms) and gap_count += the msgs missed. Then expected_sequence = packet_end.
- frame_error = packet_error and a frame_error pulse (disarms). skip_msgs = msgs at the front of a late packet that were already applied (read past, not sent on).

![itch_parser FSM](docs/parser_fsm.png)

- tdata, tvalid, tready, tlast = the s_axis_ input from the deframer. Every arc needs tvalid & tready (tready = !fsm_tvalid | fsm_tready, so a full skid buffer stalls the parser).
- tlast = the last byte of 1 msg (from MoldUDP's length field). A msg only goes to the book when its ITCH length and tlast land on the same byte.
- msg_length(type) = that type's ITCH 5.0 length, 0 if it isn't a real type. READ_TYPE also latches msg_type = decode_type(tdata), which is MSG_NONE for types the book doesn't use.
- Every READ_BODY byte gets written into the msg field at byte_index. On the last byte the msg also keeps its arrival stamps from tuser.
- msg_error = a msg_error pulse (disarms) and msg_error_count++.

![order_book FSM](docs/order_book_fsm.png)

- msg = s_axis_tdata (the msg_t from the parser). accept = s_axis_tvalid & s_axis_tready & msg.stock_locate == cfg_stock_locate, a msg for our symbol (s_axis_tready = IDLE & !book_clearing). Every state but IDLE moves every cycle.
- MSG_ADD, MSG_RPL, etc. in a condition = curr_msg.msg_type is that type (msg.msg_type out of IDLE). ref, price = the msg's order_ref_num and price. hash = hash_order_ref.
- ladder = bid_levels or ask_levels, by the order's side. match_found = the ref matched 1 of the bucket's 4 entries (all compared at once). write L3 + L2 = the bucket and the price level.
- top_leaving = this E/D/X/U empties the top level and its side has more levels, so the new top isn't known yet (UPDATE doesn't publish, WALK finds it).
- walk_done = walk_found | (walk_count == 1023 & !walk_crossed_dollar). (Named here for space, not an RTL signal.) A walk that never crossed $1 saw every slot once, so the best level it saw is the top.
- The diamond is a choice point: WALK and RESCAN both end there, and it goes back to READ_BUCKET when a U's add half is still to do (rpl_pending).
- A U runs twice: its delete half, then UPDATE turns curr_msg into the add half (new_order_ref_num, same side) and goes back to READ_BUCKET (through WALK first if the delete emptied the top). book_valid waits for the add half.
- UPDATE also does overflow_count++ (no free slot for an add) or level_collision_count++ (the ladder slot holds another price). Either one drops book_ok and skips book_valid, unless it's a U's add half.
- The dashed arc also zeroes the level counts, rpl_pending, trading_state and nasdaq_op_halted, so the new symbol waits for its own H.

## Testing
- A Verilator testbench per module, plus one end to end from raw packets to a fired order.
- A C++ reference model of the book, built differently on purpose so they can't share a bug. It gets checked against the RTL after every message on random streams and on a full real Nasdaq day.
- SVAs for the rules that should never break (AXI handshakes, no crossed book, never firing when blocked).
- Every bug fix starts with a test that fails on the old RTL, and then I break the fix on purpose to make sure the test catches it.

## Scope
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
- [ ] Formal proofs of the SVAs (SymbiYosys or JasperGold)
- [ ] L3 into URAM and a bigger ladder (a real day peaks at 37,068 orders and 4,227 levels a side in one symbol)
- [ ] Multi-symbol: the busiest 100 symbols, top 25 levels each on chip, the rest in DRAM
- [ ] ASIC flow with Genus/Innovus to find PPA in SRAM instead of LUTRAM
- [ ] Scatter-gather DMA for a real throughput number
- [ ] Order entry: OUCH encoder and order tracker, behind a risk gate
- [ ] Network block design: 10G Ethernet in (UDP market data) and out (OUCH over TCP), same core as the DMA replay rig
- [ ] Exchange simulator on a PC (tcpreplay for the ITCH day, an OUCH matching engine for acks and fills) so the whole loop runs over a real cable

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
- fpga/ has constraints and the Vivado scripts.
- sw/ is the board side (PYNQ driver, packet generator).
- docs/ is the diagrams.

## License
Apache 2.0, see LICENSE. Copyright 2026 Nethaka Haldo.
