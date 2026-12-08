import argparse
import difflib
from pathlib import Path
import re
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
CORPUS = ROOT / 'tests' / 'abi_coff'
STATIC_ADJUSTOR = re.compile(r'@[GOW](?:[0-9]|[A-P]+@)E[GH]?[A-D]')


def defined_functions(nm, obj, special_member_prefixes, pinned_names):
    listing = subprocess.check_output([nm, '--extern-only', '--defined-only', obj], text=True)
    adjustors_only = pinned_names and all(STATIC_ADJUSTOR.search(name) for name in pinned_names)
    check_type_descriptors = any(name.startswith('??_R0') for name in pinned_names)
    symbols = []
    for line in listing.splitlines():
        _, kind, name = line.split(maxsplit=2)
        if adjustors_only:
            if kind == 'T' and name.startswith('?') and STATIC_ADJUSTOR.search(name):
                symbols.append(name)
            continue
        # Some fixtures generate incidental special members. Check a special-member
        # family only when the fixture pins symbols from that family. A pinned
        # adjusting thunk does not imply that the ordinary vector deleting
        # destructor is pinned too: MSVC emits both, Clang emits only the thunk.
        if name.startswith('??_E') and '@@W' not in name and name not in pinned_names:
            continue
        ordinary = name.startswith('?') and not name.startswith('??')
        if kind == 'T' and (ordinary or name.startswith(special_member_prefixes)):
            symbols.append(name)
        elif check_type_descriptors and kind == 'D' and name.startswith('??_R0'):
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
            undefined_fixture = fixture.with_suffix('.undefined')
            expected_undefined = None
            if undefined_fixture.exists():
                expected_undefined = sorted(undefined_fixture.read_text(encoding='ascii').splitlines(keepends=True))
            # ??$ covers function-template ids (??$name@Args@...) and the
            # constructor-template family (??$?0...).
            prefixes = ('??0', '??$', '??1', '??4', '??_D', '??_G', '??_E')
            special_member_prefixes = tuple(prefix for prefix in prefixes if any(name.startswith(prefix) for name in expected))
            commands = {
                'Clang': [args.clang, '--target=x86_64-pc-windows-msvc', '-fsized-deallocation'],
                'FlashCpp': [args.compiler.resolve(), '--log-level=1'],
            }
            for compiler, command in commands.items():
                obj = Path(tmp) / f'{stem}-{compiler}.obj'
                result = subprocess.run([*command, '-std=c++20', '-c', fixture, '-o', obj], capture_output=True, text=True)
                if result.returncode:
                    print(result.stdout + result.stderr)
                    return result.returncode
                actual = [name + '\n' for name in defined_functions(args.nm, obj, special_member_prefixes, set(expected))]
                passed &= compare(expected, actual, f'{stem} ({compiler})')
                if expected_undefined is not None:
                    listing = subprocess.check_output([args.nm, '--undefined-only', obj], text=True)
                    undefined = sorted(line.split()[-1] + '\n' for line in listing.splitlines())
                    passed &= compare(expected_undefined, undefined, f'{stem} undefined ({compiler})')
            print(f'{stem}: checked {len(expected)} decorated COFF functions against Clang')
    return 0 if passed else 1


if __name__ == '__main__':
    raise SystemExit(main())
