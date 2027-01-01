"""Run with paths to caldril-compile and caldril-run, with std beside each tool."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

# RMOD-ENVELOPE-001, RMOD-SECTIONS-007(7), TS-LIBRARY-011(34), TS-JSON-002(4).
def output_fields(data):
    def word(pos):
        return struct.unpack_from('<I', data, pos)[0]

    pos = next(word(i + 4) for i in range(16, 16 + word(8) * 12, 12) if word(i) == 11)
    pos += 4  # CLASSES schema

    def count():
        nonlocal pos
        value = 0
        shift = 0
        while True:
            byte = data[pos]
            pos += 1
            value |= (byte & 127) << shift
            if byte < 128:
                return value
            shift += 7

    for _ in range(count()):
        prefix = pos + 17
        flags = data[pos + 4]
        # RMOD-SECTIONS-007. Skip optional output, access and write metadata.
        pos += 17 + (4 if flags & 64 else 0) + (4 if flags & 32 else 0) + (1 if flags & 16 else 0)
        fields = []
        for _ in range(count()):
            field = data[pos + 12]
            named = field & 128
            if named:
                fields.append(pos)
            pos += (21 if field & (128 | 32) else 17) + (8 if field & 64 else 0) + (4 if field & 16 else 0)
        refs = count()
        if len(fields) == 3:
            assert refs == 1
            assert flags & 0xc0 == 0xc0
            return fields, pos, prefix
        pos += refs * 4
    raise AssertionError('missing three-field description')


def check(compiler, runner, directory):
    source = directory / 'walk.ts'
    module = directory / 'walk.rmod'
    source.write_text("""
        function run(): void {
          for (let i = 0; i < 2000; i++) {
            const held: unknown = { a: i, b: "x", c: true };
            if (typeof held === "function" || typeof held === "symbol" || held === undefined) throw new Error("not JSON");
            console.log(held, JSON.stringify(held));
          }
        }
        run();
    """)
    subprocess.run([compiler, 'compile', '--level', '4', source, '--output', module], check=True)

    def run(*args):
        return subprocess.run([runner, module, '--allow', 'console', *args],
                              text=True, capture_output=True)

    # Repeated output allocations cross the ordinary collection threshold.
    result = run()
    assert result.returncode == 0, result.stderr
    assert result.stdout.splitlines() == [
        f'{{ a: {i}, b: "x", c: true }} {{"a":{i},"b":"x","c":true}}' for i in range(2000)]
    short = run('--max-instructions', '25000')
    assert short.returncode and 'budget' in short.stderr and 0 < len(short.stdout.splitlines()) < 2000

    original = module.read_bytes()
    (number, string, boolean), reference, prefix = output_fields(original)
    for offset, replacement, reason in [
            (4, b'\x09', 'unsupported module version'),
            (prefix, b'\xff' * 4, 'invalid output flags'),
            (number + 12, b'\xc0', 'invalid presence metadata'),
            (number + 17, b'\xff' * 4, 'invalid output member'),
            (boolean + 17, original[string + 17:string + 21], 'invalid output member'),
            (number + 4, struct.pack('<I', 4), 'invalid output storage'),
            (string, b'\xff' * 4, 'invalid output member'),
            (reference, original[number:number + 4], 'inconsistent output layout')]:
        changed = bytearray(original)
        changed[offset:offset + len(replacement)] = replacement
        module.write_bytes(changed)
        refused = run()
        assert refused.returncode and reason in refused.stderr, refused.stderr


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as work:
        check(sys.argv[1], sys.argv[2], Path(work))
