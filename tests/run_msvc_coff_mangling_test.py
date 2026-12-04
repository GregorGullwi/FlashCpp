import argparse
import difflib
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
CORPUS = ROOT / 'tests' / 'abi_coff'


def defined_functions(nm, obj):
    listing = subprocess.check_output([nm, '--extern-only', '--defined-only', obj], text=True)
    symbols = []
    for line in listing.splitlines():
        _, kind, name = line.split(maxsplit=2)
        # These fixtures pin ordinary functions. FlashCpp can also emit implicit ctors.
        if kind == 'T' and name.startswith('?') and not name.startswith('??'):
            symbols.append(name)
    return sorted(symbols)


def compare(expected, actual, label):
    if expected == actual:
        return True
    print(''.join(difflib.unified_diff(expected, actual, 'pinned COFF symbols', label, lineterm='\n')))
    return False


def main():
    parser = argparse.ArgumentParser(description='Compare x64 COFF function symbols with pinned Clang/MSVC names.')
    parser.add_argument('corpora', nargs='*', help='Fixture stems from tests/abi_coff (default: all)')
    parser.add_argument('--compiler', type=Path, default=ROOT / 'x64' / 'Sharded' / 'FlashCppMSVC.exe')
    parser.add_argument('--clang', default='clang++')
    parser.add_argument('--nm', default='llvm-nm')
    args = parser.parse_args()
    stems = args.corpora or sorted(path.stem for path in CORPUS.glob('*.txt'))
    passed = True
    with tempfile.TemporaryDirectory(prefix='flashcpp-coff-abi-') as tmp:
        for stem in stems:
            fixture = CORPUS / f'{stem}.cpp'
            expected = sorted((CORPUS / f'{stem}.txt').read_text(encoding='ascii').splitlines(keepends=True))
            commands = {
                'Clang': [args.clang, '--target=x86_64-pc-windows-msvc'],
                'FlashCpp': [args.compiler.resolve(), '--log-level=1'],
            }
            for compiler, command in commands.items():
                obj = Path(tmp) / f'{stem}-{compiler}.obj'
                result = subprocess.run([*command, '-std=c++20', '-c', fixture, '-o', obj], capture_output=True, text=True)
                if result.returncode:
                    print(result.stdout + result.stderr)
                    return result.returncode
                actual = [name + '\n' for name in defined_functions(args.nm, obj)]
                passed &= compare(expected, actual, f'{stem} ({compiler})')
            print(f'{stem}: checked {len(expected)} decorated COFF functions against Clang')
    return 0 if passed else 1


if __name__ == '__main__':
    raise SystemExit(main())
