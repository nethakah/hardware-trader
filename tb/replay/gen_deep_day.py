# fake ITCH day with deep books (way past 105 levels a side), the only one that reaches tier_sizing's skip past the deepest window
# python3 tb/replay/gen_deep_day.py deep.gz
import gzip, random, struct, sys
random.seed(11)
out = []
t = [34200_000_000_000]
def hdr(ty, loc):
    t[0] += random.randint(200, 20000)
    return bytes([ord(ty)]) + struct.pack('>HH', loc, 0) + t[0].to_bytes(6, 'big')
def rec(m): out.append(struct.pack('>H', len(m)) + m)
syms = {1: ('DEEP', 4000, 600), 2: ('MID', 800, 150), 3: ('THIN', 50, 20)}
for loc, (s, _, _) in syms.items():
    rec(hdr('R', loc) + s.encode().ljust(8) + b'QN' + struct.pack('>I', 100) + b'NC  PNN1N' + struct.pack('>I', 0) + b'N')
live = {l: {} for l in syms}
nref = [1]
mid = {1: 500000, 2: 2000000, 3: 9000} # THIN sits under $1 (sub-penny ticks)
for i in range(150000):
    loc = random.choice([1, 1, 1, 2, 2, 3])
    name, target, width = syms[loc]
    L = live[loc]
    if random.random() < 0.01: mid[loc] += 100 * random.randint(-3, 3)
    tick = 100 if mid[loc] >= 10000 else 1
    def px(buy):
        d = int(random.expovariate(1 / (width / 4))) % width
        return mid[loc] - tick * (1 + d) if buy else mid[loc] + tick * d
    r = random.random()
    if not L or (r < 0.5 and len(L) < target):
        buy = random.random() < 0.5
        ref = nref[0]; nref[0] += 1; p = px(buy); sh = random.randint(1, 500)
        L[ref] = [buy, p, sh]
        rec(hdr('A', loc) + struct.pack('>Q', ref) + (b'B' if buy else b'S') + struct.pack('>I', sh) + name.encode().ljust(8) + struct.pack('>I', p))
        continue
    ref = random.choice(list(L.keys())); buy, p, sh = L[ref]
    k = random.random()
    if k < 0.35:
        rec(hdr('D', loc) + struct.pack('>Q', ref)); del L[ref]
    elif k < 0.55:
        n = random.randint(1, sh)
        rec(hdr('E', loc) + struct.pack('>Q', ref) + struct.pack('>I', n) + struct.pack('>Q', i))
        if n >= sh: del L[ref]
        else: L[ref][2] -= n
    elif k < 0.75:
        n = random.randint(1, sh)
        rec(hdr('X', loc) + struct.pack('>Q', ref) + struct.pack('>I', n))
        if n >= sh: del L[ref]
        else: L[ref][2] -= n
    else:
        new = nref[0]; nref[0] += 1; np_ = p if random.random() < 0.3 else px(buy); ns = random.randint(1, 500)
        rec(hdr('U', loc) + struct.pack('>Q', ref) + struct.pack('>Q', new) + struct.pack('>I', ns) + struct.pack('>I', np_))
        del L[ref]; L[new] = [buy, np_, ns]
with gzip.open(sys.argv[1], 'wb') as f: f.write(b''.join(out))
print(len(out), 'msgs')
