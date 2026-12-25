'''
sudo -E python3 run.py
'''

from pynq import allocate, Overlay
import numpy, time, os

CORE_PERIOD_NS = 4.167 # 1/240 MHz

# matching localparams in csr module
REG_CONTROL = 0x00 # [0] arm, [2] gap [3] fired [4] broken framing [5] another session [6] risk gate blocked an order. those 5 block arming, write 1 to clear
REG_TRIGGER_PRICE = 0x04
REG_ORDER_SHARES = 0x08
REG_SPREAD_MAX = 0x0C
REG_SIZE_MIN = 0x10
REG_STOCK_LOCATE = 0x14
REG_SIDE = 0x18 # 1 = buy
REG_COMMIT = 0x1C # puts all the settings above in use at once, and disarms
REG_BEST_BID_PRICE = 0x20
REG_BEST_BID_SHARES = 0x24
REG_BEST_ASK_PRICE = 0x28
REG_BEST_ASK_SHARES = 0x2C
REG_SPREAD = 0x30
REG_FIRE_COUNT = 0x34
REG_PACKET_COUNT = 0x38
REG_GAP_COUNT = 0x3C
REG_MISS_COUNT = 0x40
REG_OVERFLOW_COUNT = 0x44
REG_LEVEL_COLLISION = 0x48
REG_FIRE_LATENCY = 0x4C
REG_LATENCY_MIN = 0x50
REG_LATENCY_MAX = 0x54
REG_INGEST_LATENCY = 0x58
REG_SYMBOL_STATE = 0x5C # [7:0] last H state, [8] Nasdaq op halt, [9] allowed to trade, [10] book ok, [11] book clearing, [12] saw the open
REG_DUP_COUNT = 0x60 # packets dropped as repeats
REG_MSG_ERROR_COUNT = 0x64 # msgs dropped because their type or length didn't match
REG_SNAPSHOT = 0x6C # everything from 0x20 to 0x64 and 0x8C to 0x98 reads what it was at the last write here
# risk limits. all 0 after a reset, and nothing gets out until they're set
REG_POSITION = 0x70 # shares we really have. writing it also says everything sent before is settled
REG_MAX_POSITION = 0x74 # most shares, long or short
REG_MAX_SHARES = 0x78 # biggest single order
REG_PRICE_BAND = 0x7C # how far past the market our price can be
REG_MIN_GAP = 0x80 # cycles between orders
REG_MAX_ORDERS = 0x84 # per window
REG_WINDOW = 0x88 # cycles, 0 = the window never ends
REG_BLOCKED_COUNT = 0x8C # orders the risk gate stopped
REG_BLOCK_REASON = 0x90 # [0] disarmed [1] halt or bad book [2] size [3] price [4] position [5] gap [6] too many [7] settings just changed

# program the fpga
ol = Overlay('tick2trade.bit')
csr = ol.tick2trade
dma = ol.axi_dma

# settings wait on the chip until the commit, so it never sees half of an order
settings = {
    REG_STOCK_LOCATE: 1,
    REG_TRIGGER_PRICE: 1230500,
    REG_ORDER_SHARES: 500,
    REG_SPREAD_MAX: 1000,
    REG_SIZE_MIN: 100,
    REG_SIDE: 1,
    REG_POSITION: 0,
    REG_MAX_POSITION: 1000,
    REG_MAX_SHARES: 500,
    REG_PRICE_BAND: 10000, # $1.00
    REG_MIN_GAP: 0,
    REG_MAX_ORDERS: 1,
    REG_WINDOW: 0,
}
for reg, value in settings.items():
    csr.write(reg, value)
csr.write(REG_COMMIT, 1)
# a new symbol wipes the book first (1024 cycles), nothing gets in until it's done
csr.write(REG_SNAPSHOT, 1)
while (csr.read(REG_SYMBOL_STATE) >> 11) & 1:
    csr.write(REG_SNAPSHOT, 1)
# the commit disarmed, so check what's really in use before arming
for reg, value in settings.items():
    if csr.read(reg) != value:
        raise SystemExit(f'setting 0x{reg:02x} reads {csr.read(reg)}, wanted {value}, not arming')
# clear, look, then arm. anything that goes wrong after the look blocks the arm
csr.write(REG_CONTROL, 0x7C)
csr.write(REG_SNAPSHOT, 1)
if csr.read(REG_GAP_COUNT) or csr.read(REG_MSG_ERROR_COUNT):
    raise SystemExit('lost or broken msgs before we even started, not arming')
csr.write(REG_CONTROL, 0x1)
control = csr.read(REG_CONTROL)
if not control & 1:
    raise SystemExit(f'refused to arm, control reads 0x{control:02x}')

# 'rb' = read+binary
f = open('itch_data.bin', 'rb')
data = f.read()
f.close()

print(f'Loaded {len(data)} B from itch_data.bin')

# gen_itch writes expected.txt so check if its there first
expected = {}
if os.path.exists('expected.txt'):
    for line in open('expected.txt'):
        key, value = line.split()
        expected[key] = int(value)

def split_packets(data):
    packets = []
    pos = 0
    while pos < len(data):
        packet_start = pos
        msg_count = int.from_bytes(data[pos+18:pos+20], 'big')
        pos += 20

        for i in range(msg_count):
            msg_len = int.from_bytes(data[pos:pos+2], 'big')
            pos += 2 + msg_len

        packets.append(data[packet_start:pos])
    return packets

packets = split_packets(data)
largest = max(len(p) for p in packets)
print(f'{len(packets)} packets; largest packet is {largest} B')

buf = allocate(shape=(largest,), dtype=numpy.uint8)

start = time.perf_counter()
for p in packets:
    # copy into front of buffer + transfer ensuring tlast lands on packet boundary
    buf[0:len(p)] = numpy.frombuffer(p, dtype=numpy.uint8)
    dma.sendchannel.transfer(buf[0:len(p)])
    dma.sendchannel.wait()
elapsed = time.perf_counter() - start

# extra time since final bytes might still be crossing CDC/draining
time.sleep(0.05)
csr.write(REG_SNAPSHOT, 1) # 1 is enough, so every number below is from the same moment

if len(data) > 10000:
    ms = elapsed * 1000
    mbps = len(data) / elapsed / 1000000
    print()
    print(f'DMA transfer: {len(data)} B in {ms:.2f}ms ({mbps:.1f}MB/s)')

print()
print(f'packet_count = {csr.read(REG_PACKET_COUNT)}')
print(f'gap_count = {csr.read(REG_GAP_COUNT)}')
print(f'dup_count = {csr.read(REG_DUP_COUNT)}')
print(f'msg_error_count = {csr.read(REG_MSG_ERROR_COUNT)}')
print(f'best_bid_price = {csr.read(REG_BEST_BID_PRICE)}')
print(f'best_ask_price = {csr.read(REG_BEST_ASK_PRICE)}')
print(f'best_bid_shares = {csr.read(REG_BEST_BID_SHARES)}')
print(f'best_ask_shares = {csr.read(REG_BEST_ASK_SHARES)}')
print(f'spread = {csr.read(REG_SPREAD)}')
print(f'fire_count = {csr.read(REG_FIRE_COUNT)}')
print(f'blocked_count = {csr.read(REG_BLOCKED_COUNT)}; last reason = 0x{csr.read(REG_BLOCK_REASON):02x}')
print(f'miss_count = {csr.read(REG_MISS_COUNT)}')
print(f'overflow_count = {csr.read(REG_OVERFLOW_COUNT)}')
print(f'level_collision = {csr.read(REG_LEVEL_COLLISION)}')

# blocked until an H 'T' arrives, so if fire_count is 0 check this first
state = csr.read(REG_SYMBOL_STATE)
h_state = chr(state & 0xFF) if (state & 0xFF) != 0 else 'none yet'
print(f'trading_state = {h_state}; nasdaq_op_halt = {(state >> 8) & 1}; allowed_to_trade = {(state >> 9) & 1}')
# [10] needs the opening S 'S' [12], then drops on the first miss / overflow / collision and stays down
print(f'book_ok = {(state >> 10) & 1}; saw_open = {(state >> 12) & 1}')

# hardware timestamps measured in fabric and given over axi-lite
cycles = csr.read(REG_FIRE_LATENCY)
print()
print(f'Decision latency: {cycles} cycles ({cycles * CORE_PERIOD_NS:.1f} ns)')

if len(expected) > 0:
    actual = dict()
    actual['best_bid_price'] = csr.read(REG_BEST_BID_PRICE)
    actual['best_bid_shares'] = csr.read(REG_BEST_BID_SHARES)
    actual['best_ask_price'] = csr.read(REG_BEST_ASK_PRICE)
    actual['best_ask_shares'] = csr.read(REG_BEST_ASK_SHARES)
    actual['spread'] = csr.read(REG_SPREAD)
    actual['miss_count'] = csr.read(REG_MISS_COUNT)
    actual['packet_count'] = csr.read(REG_PACKET_COUNT)

    failures = 0
    print()
    for k in expected:
        fpga = actual[k]
        model = expected[k]
        if fpga != model:
            print(f'Mismatch on key = {k}; hardware = {fpga}; model = {model}')
            failures += 1

    overflow = csr.read(REG_OVERFLOW_COUNT)
    if overflow != 0:
        print(f'ERROR: overflow_count = {overflow}; lower MAX_LIVE_ORDERS to fix this')
        failures += 1
    gaps = csr.read(REG_GAP_COUNT)
    if gaps != 0:
        print(f'ERROR: gap_count = {gaps}; deframer lost the sequence')
        failures += 1

    if failures == 0:
        print('PASSED!')
    else:
        print(f'FAILED ({failures} mismatches)')

# free the block we were using
buf.freebuffer()