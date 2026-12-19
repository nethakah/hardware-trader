# fake ITCH day: 6 symbols with known shapes (tight, wide, huge, halts, misses, every book type) for replay_book, replay_rtl and tier_sizing
# python3 tb/replay/gen_fake_day.py fake.gz
import gzip, random, struct, sys
random.seed(7)
out = []
ts = [34200_000_000_000]
def T():
    ts[0] += random.randint(1000, 50000); return ts[0]
def hdr(t, loc): return bytes([ord(t)]) + struct.pack('>HH', loc, 0) + T().to_bytes(6, 'big')
def stock(s): return s.encode().ljust(8, b' ')
def emit(m): out.append(m)
emit(hdr('S', 0) + b'O')
syms = {1:'AAA', 2:'BBB', 3:'CCC', 4:'DDD', 5:'EEE', 6:'FFF'}
for loc, s in syms.items():
    emit(hdr('R', loc) + stock(s) + b'Q' + b'N' + struct.pack('>I', 100) + b'N' + b'C' + b'  ' + b'P' + b'N' + b'N' + b'1' + b'N' + struct.pack('>I', 0) + b'N')
for loc, s in syms.items():
    emit(hdr('H', loc) + stock(s) + b'T' + b' ' + b'    ')
live = {l: {} for l in syms} # ref -> [buy, price, shares]
nref = [1_000_000]
def price(loc, buy):
    # tight: 10 levels a side, span < 1024 ticks
    if loc in (1, 4):
        return (999000 + 100*random.randint(0, 9)) if buy else (1000000 + 100*random.randint(0, 9))
    # wide: 100 levels a side, so ladder collisions
    if loc == 2:
        return (990000 + 100*random.randint(0, 99)) if buy else (1000000 + 100*random.randint(0, 99))
    if loc == 5:
        return (999000 + 100*random.randint(0, 9)) if buy else (1000000 + 100*random.randint(0, 9))
    # very wide with few orders, so a collision without an overflow
    if loc == 6:
        return (900000 + 100*random.randint(0, 999)) if buy else (1000000 + 100*random.randint(0, 999))
    return (999000 + 100*random.randint(0, 9)) if buy else (1000000 + 100*random.randint(0, 9))
target = {1: 400, 2: 300, 3: 5000, 4: 300, 5: 25, 6: 60}
counts = {1: 60000, 2: 20000, 3: 20000, 4: 20000, 5: 30000, 6: 20000}
schedule = [l for l in syms for _ in range(counts[l])]
random.shuffle(schedule)
halts = {5000: ('H', 'H'), 6000: ('H', 'T'), 8000: ('h', 'QH'), 9000: ('h', 'BH'), 11000: ('h', 'QT'), 12000: ('H', 'P'), 12500: ('H', 'T')}
dcount = 0
for i, loc in enumerate(schedule):
    if loc == 4:
        dcount += 1
        if dcount in halts:
            k, v = halts[dcount]
            if k == 'H': emit(hdr('H', 4) + stock('DDD') + v.encode() + b' ' + b'T1  ')
            else: emit(hdr('h', 4) + stock('DDD') + v.encode())
    if random.random() < 0.05: # noise: a trade msg (P) for some symbol
        emit(hdr('P', loc) + struct.pack('>Q', 0) + b'B' + struct.pack('>I', 100) + stock(syms[loc]) + struct.pack('>I', 1000000) + struct.pack('>Q', i))
    L = live[loc]
    r = random.random()
    if not L or (r < 0.45 and len(L) < target[loc]):
        buy = random.random() < 0.5
        ref = nref[0]; nref[0] += random.randint(1, 50)
        p = price(loc, buy); sh = random.randint(1, 1000)
        L[ref] = [buy, p, sh]
        if random.random() < 0.2:
            emit(hdr('F', loc) + struct.pack('>Q', ref) + (b'B' if buy else b'S') + struct.pack('>I', sh) + stock(syms[loc]) + struct.pack('>I', p) + b'GSCO')
        else:
            emit(hdr('A', loc) + struct.pack('>Q', ref) + (b'B' if buy else b'S') + struct.pack('>I', sh) + stock(syms[loc]) + struct.pack('>I', p))
        continue
    if random.random() < 0.002: # a miss
        if loc != 5: emit(hdr('D', loc) + struct.pack('>Q', 999_999_999_999))
        continue
    ref = random.choice(list(L.keys()))
    buy, p, sh = L[ref]
    k = random.random()
    if k < 0.15: # E or C
        n = random.randint(1, sh + 50)
        if random.random() < 0.3:
            emit(hdr('C', loc) + struct.pack('>Q', ref) + struct.pack('>I', n) + struct.pack('>Q', i) + b'Y' + struct.pack('>I', p))
        else:
            emit(hdr('E', loc) + struct.pack('>Q', ref) + struct.pack('>I', n) + struct.pack('>Q', i))
        if n >= sh: del L[ref]
        else: L[ref][2] -= n
    elif k < 0.3: # X
        n = random.randint(1, sh)
        emit(hdr('X', loc) + struct.pack('>Q', ref) + struct.pack('>I', n))
        if n >= sh: del L[ref]
        else: L[ref][2] -= n
    elif k < 0.55: # U
        nr = nref[0]; nref[0] += random.randint(1, 50)
        np_ = price(loc, buy); ns = random.randint(1, 1000)
        emit(hdr('U', loc) + struct.pack('>QQ', ref, nr) + struct.pack('>I', ns) + struct.pack('>I', np_))
        del L[ref]; L[nr] = [buy, np_, ns]
    else: # D
        emit(hdr('D', loc) + struct.pack('>Q', ref)); del L[ref]
emit(hdr('S', 0) + b'C')
with gzip.open(sys.argv[1], 'wb') as f:
    for m in out:
        f.write(struct.pack('>H', len(m)) + m)
print(len(out), 'msgs')
