from collections import Counter, defaultdict
from pathlib import Path
import subprocess
import sys

for filename in sys.argv[1:]:
    pcs = defaultdict(Counter)
    fallbacks = {}
    for line in Path(filename).read_text().splitlines():
        library, address, symbol = line.split('\t')
        pcs[library][address] += 1
        fallbacks[library, address] = symbol
    counts = Counter()
    for library, addresses in pcs.items():
        symbols = ['??'] * len(addresses)
        # In a stripped library, addr2line may guess the preceding exported
        # symbol for an address outside that symbol. Keep dladdr's answer there.
        if Path(library).is_file() and ' .symtab ' in subprocess.check_output(
                ['readelf', '-SW', library], text=True):
            symbols = subprocess.check_output(
                ['addr2line', '-f', '-C', '-e', library],
                input='\n'.join(addresses) + '\n', text=True).splitlines()[::2]
        for address, symbol in zip(addresses, symbols, strict=True):
            if symbol == '??':
                symbol = fallbacks[library, address]
            counts[Path(library).name, symbol] += addresses[address]
    total = counts.total()
    print(f'{filename}: {total} samples')
    for (library, symbol), n in counts.most_common(18):
        print(f'{100*n/total:6.2f}% {n:6d} {library} {symbol}')
