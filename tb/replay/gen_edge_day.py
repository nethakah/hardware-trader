# fake ITCH day where 1 best bid bounces in and out, so tier_sizing's moved orders can be checked against numbers worked out by hand
# bids at $100.00 and $99.99 rest, then 10x: a new best at $100.01 arrives and gets deleted
# N=1: k=0 moves 20 (100.00 out to DRAM and back every cycle), k=1 moves 1 (99.99 out once), k=2 and k=5 move 0
# python3 tb/replay/gen_edge_day.py edge.gz && ./tb/replay/tier_sizing edge.gz --check
import gzip, struct, sys
out = []
t = [34200_000_000_000]
def hdr(ty):
    t[0] += 1000
    return bytes([ord(ty)]) + struct.pack('>HH', 1, 0) + t[0].to_bytes(6, 'big')
def rec(m): out.append(struct.pack('>H', len(m)) + m)
def add(ref, price): rec(hdr('A') + struct.pack('>Q', ref) + b'B' + struct.pack('>I', 100) + b'EDGE    ' + struct.pack('>I', price))
def dele(ref): rec(hdr('D') + struct.pack('>Q', ref))
rec(hdr('R') + b'EDGE    ' + b'QN' + struct.pack('>I', 100) + b'NC  PNN1N' + struct.pack('>I', 0) + b'N')
add(1, 1000000)
add(2, 999900)
for i in range(10):
    add(100 + i, 1000100)
    dele(100 + i)
with gzip.open(sys.argv[1], 'wb') as f: f.write(b''.join(out))
