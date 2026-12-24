# FSMs
The 3 state machines in the pipeline. The pictures have the main path, and the notes under each one have the rest.

## moldudp_deframer
Reads each UDP packet byte by byte, checks its sequence number, and hands every ITCH message inside it to the parser.

![moldudp_deframer FSM](deframer_fsm.png)

- Every arc also needs `tvalid & tready`, and `!tlast` unless it says `tlast`.
- Dashed arc: the packet ended somewhere it shouldn't, so flag a frame error and start fresh on the next one.
- `behind`: the packet is older than the one we expect.
- `old`: we've already seen everything in it.
- A packet from another session goes to DROP too. Its sequence numbers have nothing to do with ours.
- A restart from software forgets the session from any state. If a packet was partway in, the rest of it gets dropped.
- `header_only`: a packet with no messages (a heartbeat).
- `gap check`: if messages were skipped, count the gap and disarm.
- `msg done`: that's 1 more message we have, so expect the next one.

## itch_parser
Reads a message's type byte, fills in its fields one byte at a time, and hands the finished message to the book.

![itch_parser FSM](parser_fsm.png)

- Every arc also needs `tvalid & tready`.
- `msg_length(tdata)`: how long that type of message is (0 = not a real type).
- A message only goes to the book if its length and `tlast` line up. If not, `msg_error` disarms.

## order_book
Applies each message to the book (add, execute, delete, replace) and finds the new best bid and ask.

![order_book FSM](order_book_fsm.png)

- `accept`: a message for our stock just came in (`msg`).
- `MSG_SYS`: a System Event. 'S' comes right before the day's first order.
- `ladder`: the price levels on the order's side (bids or asks).
- `top_leaving`: the best price just emptied, so WALK looks for the next one.
- `walk_done`: WALK found it, or checked every price.
- A replace runs twice: delete the old order, then add the new one (`rpl_pending`).
- Dashed arc: switching stocks wipes the book. So does a restart.
