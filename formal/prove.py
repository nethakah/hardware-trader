'''
pip install yowasp-yosys
python3 formal/prove.py
proves the rules in top_csr_rules.sv for every possible input (or shows how to break one),
then checks the situations they're about can really happen
'''
import pathlib, re, subprocess, sys, tempfile

REPO = pathlib.Path(__file__).resolve().parent.parent
MAX_STEPS = 12 # the longest situation below takes 10 cycles from reset
SITUATIONS = [ # same order as f_cov, bit 0 first
    'armed with real settings', 'read and write landing together', 'write past a stuck read', 'read past a stuck write response',
    'a 2nd write waiting on a stuck response', 'commit while armed', 'gap, fire and framing at once', 'gap beats an arm',
    'clearing a trip', 'arm refused', 'partial write', 'data before address',
    'another session while armed', 'restart while armed', 'a read on the same edge as a snapshot',
]

def solve(rtl, rules, define='', induction=True):
    work = pathlib.Path(tempfile.mkdtemp())
    (work / 't.sv').write_text(rtl.replace('\nendmodule', '\n' + rules + '\nendmodule'))
    # tempinduct = check it from reset, then that any state passing the rules only leads to another one that does
    # baseonly = just the first half, so a failure is always a real run from reset
    mode = '-tempinduct' if induction else '-tempinduct -tempinduct-baseonly'
    script = (
        f'read_verilog -sv -formal {define} t.sv; prep -top top_csr -flatten; chformal -lower; opt -full; '
        f'sat {mode} -prove-asserts -set-assumes -maxsteps {MAX_STEPS} -show-ports -verify top_csr'
    )
    run = subprocess.run(['yowasp-yosys', '-p', script], cwd=work, capture_output=True, text=True)
    return run.returncode, run.stdout + run.stderr

def main():
    rtl = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else REPO / 'rtl/top_csr.sv').read_text()
    rules = (REPO / 'formal/top_csr_rules.sv').read_text()
    code, out = solve(rtl, rules)
    if code != 0 or 'Induction step proven' not in out:
        print(out[-6000:])
        raise SystemExit('NOT PROVEN')
    print('PROVEN: every rule holds for any input, any number of cycles after a reset')

    # drop the rules so the only thing that can fail is the situation itself
    model, covers = rules.split('`ifdef COVER')
    model = re.sub(r'(?s)always_comb if \(p_valid\) begin.*?\nend\n', '', model)
    for i, name in enumerate(SITUATIONS):
        code, out = solve(rtl, model + '`ifdef COVER' + covers, f'-DCOVER={i}', induction=False)
        if code == 0 or 'model found' not in out:
            raise SystemExit(f'never happens, so its rule was never tested: {name}')
        cycles = re.findall(r'\[base case (\d+)\]', out)[-1]
        print(f'can happen ({cycles} cycles): {name}')

if __name__ == '__main__':
    main()
