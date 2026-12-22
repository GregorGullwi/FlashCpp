import argparse
import difflib
import hashlib
from pathlib import Path
import re
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
CORPUS = ROOT / 'tests' / 'abi_coff'
STATIC_ADJUSTOR = re.compile(r'@[GOW](?:[0-9]|[A-P]+@)E[GH]?[A-D]')
DATA_SYMBOL_STEMS = {'data_symbols', 'data_symbols_reversed'}
CALL_TARGET_PREFIXES = {
    'address_owners': ('??0', '?consume@'),
    'null_member_owners': ('??0?$Typed@',),
    'constructor_templates': ('??$?0', '??$count_values@', '??0?$ValueTags@', '??0?$IndexedTags@'),
    'long_template_names': ('??@',),
    'test_msvc_function_template_ids': ('??$?', '??$auto_null_argument@', '??$typed_null_argument@', '??$mixed_null_pack@', '??$null_member'),
}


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


def defined_data_symbols(nm, obj):
    listing = subprocess.check_output([nm, '--extern-only', '--defined-only', obj], text=True)
    symbols = []
    for line in listing.splitlines():
        parts = line.split()
        if len(parts) != 3:
            continue
        _, kind, name = parts
        if kind in {'B', 'D', 'R'}:
            symbols.append(name)
    return sorted(symbols)


def compare(expected, actual, label):
    if expected == actual:
        return True
    print(''.join(difflib.unified_diff(expected, actual, 'pinned COFF symbols', label, lineterm='\n')))
    return False


def msvc_name_hash(name):
    return '??@' + hashlib.md5(name.encode('ascii')).hexdigest() + '@'


def check_long_name_boundary(compiler, command, nm, readobj, tmp):
    below_limit = 'a' * 4087
    at_limit = 'b' * 4088
    external = 'c' * 4088
    c_linkage = 'd' * 4096
    fixture = tmp / 'long_name_boundary.cpp'
    fixture.write_text(
        f'void {below_limit}() {{}}\n'
        f'__declspec(dllexport) void {at_limit}() {{}}\n'
        f'int {external}();\n'
        f'extern "C" int (*function_pointer)() = {external};\n'
        f'extern "C" int call_external() {{ return {external}(); }}\n'
        f'extern "C" void {c_linkage}() {{}}\n',
        encoding='ascii',
    )
    obj = tmp / f'long-name-boundary-{compiler}.obj'
    result = subprocess.run([*command, '-std=c++20', '-c', fixture, '-o', obj], capture_output=True, text=True)
    if result.returncode:
        print(result.stdout + result.stderr)
        return False

    exported_symbol = msvc_name_hash(f'?{at_limit}@@YAXXZ')
    external_symbol = msvc_name_hash(f'?{external}@@YAHXZ')
    listing = subprocess.check_output([nm, '--extern-only', obj], text=True)
    symbols = sorted(line.split()[-1] + '\n' for line in listing.splitlines())
    expected = sorted(f'{name}\n' for name in (
        f'?{below_limit}@@YAXXZ', exported_symbol, external_symbol, c_linkage, 'function_pointer', 'call_external',
    ))
    passed = compare(expected, symbols, f'long name boundary ({compiler})')
    obj_info = subprocess.check_output([readobj, '--relocations', '--coff-directives', obj], text=True)
    for kind in ('ADDR64', 'REL32'):
        if f'IMAGE_REL_AMD64_{kind} {external_symbol} ' not in obj_info:
            print(f'{compiler}: missing {kind} relocation to {external_symbol}')
            passed = False
    if not re.search(rf'/EXPORT:"?{re.escape(exported_symbol)}"?(?:\s|$)', obj_info, re.IGNORECASE):
        print(f'{compiler}: missing export directive for {exported_symbol}')
        passed = False
    return passed


def check_long_rtti_names(compiler, command, nm, tmp):
    name = 'r' * 4090
    type_encoding = f'?AU{name}@@'
    fixture = tmp / 'long_rtti_names.cpp'
    fixture.write_text(
        f'struct {name} {{ virtual int read(); int value; }};\n'
        f'int {name}::read() {{ return value; }}\n'
        f'extern "C" int get_value(int n) {{ {name} object; object.value = n; return object.read(); }}\n',
        encoding='ascii',
    )
    obj = tmp / f'long-rtti-names-{compiler}.obj'
    result = subprocess.run([*command, '-std=c++20', '-c', fixture, '-o', obj], capture_output=True, text=True)
    if result.returncode:
        print(result.stdout + result.stderr)
        return False

    vftable = msvc_name_hash(f'??_7{name}@@6B@')
    descriptor = msvc_name_hash(f'??_R0{type_encoding}@8')
    listing = subprocess.check_output([nm, '--extern-only', '--defined-only', obj], text=True)
    symbols = {line.split()[-1] for line in listing.splitlines()}
    missing = {vftable, vftable + '??_R4@', descriptor} - symbols
    if missing:
        print(f'{compiler}: missing RTTI symbols {sorted(missing)}')
    # Older Clang releases emit the full runtime name. MSVC hashes it separately.
    runtime_name = ('.' + msvc_name_hash(type_encoding)).encode('ascii') + b'\0'
    if compiler == 'FlashCpp' and runtime_name not in obj.read_bytes():
        print(f'{compiler}: missing hashed TypeDescriptor runtime name {runtime_name!r}')
        return False
    return not missing


def check_anonymous_nested_owner_compatibility(command, nm, tmp):
    # COFF still uses the same compatibility spelling for a plain nested owner
    # in either scope. Replace this check when anonymous-namespace identity is
    # represented in the COFF encoder and can be compared with the native ABI.
    symbols = []
    declaration = 'struct Outer { struct Inner { int value; }; };\n'
    for scope in ('global', 'anonymous'):
        fixture = tmp / f'nested-owner-{scope}.cpp'
        owner = declaration if scope == 'global' else f'namespace {{ {declaration}}}\n'
        fixture.write_text(
            owner + 'template<class T> int read_nested(T value) { return value.value; }\n'
            'int use_nested() { Outer::Inner value{7}; return read_nested(value); }\n',
            encoding='ascii',
        )
        obj = tmp / f'nested-owner-{scope}.obj'
        result = subprocess.run([*command, '-std=c++20', '-c', fixture, '-o', obj], capture_output=True, text=True)
        if result.returncode:
            print(result.stdout + result.stderr)
            return False
        listing = subprocess.check_output([nm, '--defined-only', obj], text=True)
        names = [line.split()[-1] for line in listing.splitlines() if line.split() and line.split()[-1].startswith('??$read_nested@')]
        if len(names) != 1:
            print(f'{scope}: expected one nested-owner template symbol, got {names}')
            return False
        symbols.append(names[0])
    if symbols[0] != symbols[1]:
        print(f'anonymous nested owner changed COFF compatibility spelling: {symbols}')
        return False
    return True


def check_nested_destructor_compatibility(command, nm, tmp):
    fixture = tmp / 'nested-destructor.cpp'
    fixture.write_text(
        'template<class T> struct Outer { struct Inner { ~Inner() {} }; };\n'
        'int use_inner() { Outer<int>::Inner object; return 0; }\n',
        encoding='ascii',
    )
    obj = tmp / 'nested-destructor.obj'
    subprocess.run([*command, '-std=c++20', '-c', fixture, '-o', obj], check=True)
    listing = subprocess.check_output([nm, '--defined-only', obj], text=True)
    names = [line.split()[-1] for line in listing.splitlines() if line.strip()]
    return compare(['??1Inner@Outer@@QEAA@XZ'], [name for name in names if name.startswith('??1Inner@')], 'nested destructor (COFF compatibility)')


def check_nested_constructor_compatibility(command, nm, tmp):
    fixture = tmp / 'nested-constructor.cpp'
    fixture.write_text(
        'template<class T> struct Outer { struct Inner { Inner() {} }; };\n'
        'int use_inner() { Outer<int>::Inner object; return 0; }\n',
        encoding='ascii',
    )
    obj = tmp / 'nested-constructor.obj'
    subprocess.run([*command, '-std=c++20', '-c', fixture, '-o', obj], check=True)
    listing = subprocess.check_output([nm, '--defined-only', obj], text=True)
    names = [line.split()[-1] for line in listing.splitlines() if line.strip()]
    return compare(['??0Inner@?$Outer@H@@QEAA@XZ'], [name for name in names if name.startswith('??0Inner@')], 'nested constructor (COFF compatibility)')


def check_partial_specialization_nested_destructor_compatibility(command, nm, tmp):
    fixture = tmp / 'partial-specialization-nested-destructor.cpp'
    fixture.write_text(
        'template<class T> struct Outer;\n'
        'template<class T> struct Outer<T*> { struct Inner { ~Inner() {} }; };\n'
        'int use_inner() { Outer<int*>::Inner object; return 0; }\n',
        encoding='ascii',
    )
    obj = tmp / 'partial-specialization-nested-destructor.obj'
    subprocess.run([*command, '-std=c++20', '-c', fixture, '-o', obj], check=True)
    listing = subprocess.check_output([nm, '--defined-only', obj], text=True)
    names = [line.split()[-1] for line in listing.splitlines() if line.strip()]
    # The long-standing COFF spelling keeps the pattern owner; this pins it.
    expected = ['??1Inner@Outer$pattern_P_I0@@QEAA@XZ']
    actual = [name for name in names if name.startswith('??1Inner@')]
    return compare(expected, actual, 'partial-specialization nested destructor (COFF compatibility)')


def check_secondary_vtable_compatibility(command, nm, tmp):
    fixture = tmp / 'secondary.cpp'
    fixture.write_text(
        'struct Left { virtual int left() { return 1; } };\n'
        'struct Right { virtual int right() { return 2; } };\n'
        'struct Widget : Left, Right { int right() override { return 3; } };\n'
        'int use_widget() { Widget w; Right* p = &w; return p->right(); }\n',
        encoding='ascii',
    )
    obj = tmp / 'secondary.obj'
    subprocess.run([*command, '-std=c++20', '-c', fixture, '-o', obj], check=True)
    listing = subprocess.check_output([nm, '--defined-only', obj], text=True)
    names = (line.split()[-1] for line in listing.splitlines() if line.strip())
    symbols = [name for name in names if name.startswith('$flash$vtable$') and not name.endswith('$col')]
    return compare(['$flash$vtable$6Widget$8$5Right'], symbols, 'secondary vtable (FlashCpp COFF control)')


ANONYMOUS_NAMESPACE_COMPONENT = re.compile(r'\?A0x[0-9A-Fa-f]+@')
ANONYMOUS_NAMESPACE_HASH = re.compile(r'\?A0x([0-9A-Fa-f]+)@')


def anonymous_data_fixture(tmp, name):
    fixture = tmp / name
    fixture.write_text(
        'namespace { int anon_value = 1; long long wide_value = 2; namespace { long long nested_value = 3; } }\n'
        'namespace named { namespace { short named_value = 4; short* named_address() { return &named_value; } } }\n'
        'namespace { struct Record { long long wide; short narrow; }; Record record = { 5, 6 }; Record* record_pointer = &record; }\n'
        'namespace { template <class T> T payload = T{}; long long* payload_address() { return &payload<long long>; } Record* payload_record_address() { return &payload<Record>; } }\n'
        'int ordinary = 7;\n'
        'int ordinary_GLOBAL__N_1 = 8;\n'
        'int* use() { return &anon_value; }\n'
        'long long* use_nested() { return &nested_value; }\n'
        'short* use_named() { return named::named_address(); }\n'
        'Record* use_record() { return &record; }\n'
        'long long* use_payload() { return payload_address(); }\n'
        'long long use_all() { return anon_value + wide_value + record.wide + record_pointer->wide + *payload_address() + payload_record_address()->wide + nested_value + *named::named_address() + ordinary + ordinary_GLOBAL__N_1; }\n',
        encoding='ascii',
    )
    return fixture


def anonymous_data_symbols(nm, obj):
    listing = subprocess.check_output([nm, '--defined-only', obj], text=True)
    symbols = {}
    for line in listing.splitlines():
        parts = line.split(maxsplit=2)
        if len(parts) == 3 and parts[1] in {'b', 'B', 'd', 'D', 'r', 'R'}:
            symbols[parts[2]] = parts[1]
    return symbols


def check_anonymous_data_canonical(compiler_command, clang_command, nm, tmp):
    # Anonymous-namespace data now uses the MSVC `?A0x<tu-hash>` owner component
    # instead of the old `::name` spelling. The hash is implementation-defined in
    # both MSVC and Clang, so compare the decorated names modulo that component,
    # and check locality plus per-translation-unit uniqueness separately.
    fixture = anonymous_data_fixture(tmp, 'anonymous-data-canonical.cpp')
    normalized = {}
    flash_hashes = set()
    passed = True
    for label, command in (('FlashCpp', compiler_command), ('Clang', clang_command)):
        obj = tmp / f'anonymous-data-canonical-{label}.obj'
        result = subprocess.run([*command, '-std=c++20', '-c', fixture, '-o', obj], capture_output=True, text=True)
        if result.returncode:
            print(result.stdout + result.stderr)
            return False
        symbols = anonymous_data_symbols(nm, obj)
        normalized[label] = sorted(ANONYMOUS_NAMESPACE_COMPONENT.sub('?A0xTU@', name) for name in symbols)
        local_count = 0
        for name, kind in symbols.items():
            if '?A0x' not in name:
                continue
            local_count += 1
            if not kind.islower():
                print(f'{label}: anonymous-namespace data is not local: {kind} {name}')
                passed = False
            if label == 'FlashCpp':
                flash_hashes.update(ANONYMOUS_NAMESPACE_HASH.findall(name))
        if local_count < 3:
            print(f'{label}: expected at least three anonymous-namespace data symbols, got {local_count}')
            passed = False
    passed &= compare(normalized['Clang'], normalized['FlashCpp'], 'anonymous namespace data (canonical COFF)')
    if len(flash_hashes) != 1:
        print(f'FlashCpp: expected one translation-unit hash, got {sorted(flash_hashes)}')
        passed = False

    other_fixture = anonymous_data_fixture(tmp, 'anonymous-data-canonical-other.cpp')
    other_obj = tmp / 'anonymous-data-canonical-other.obj'
    result = subprocess.run([*compiler_command, '-std=c++20', '-c', other_fixture, '-o', other_obj], capture_output=True, text=True)
    if result.returncode:
        print(result.stdout + result.stderr)
        return False
    other_hashes = set()
    for name in anonymous_data_symbols(nm, other_obj):
        other_hashes.update(ANONYMOUS_NAMESPACE_HASH.findall(name))
    if len(other_hashes) != 1 or flash_hashes & other_hashes:
        print(f'FlashCpp: translation-unit hashes must differ: {sorted(flash_hashes)} vs {sorted(other_hashes)}')
        passed = False
    return passed


def anonymous_class_static_member_fixture(tmp, name):
    fixture = tmp / name
    fixture.write_text(
        'namespace {\n'
        'struct Record { long long wide; short narrow; };\n'
        'struct Cell { static int small; static long long wide; static Record payload; };\n'
        'int Cell::small = 1;\n'
        'long long Cell::wide = 2;\n'
        'Record Cell::payload = {3, 4};\n'
        'struct Nested { struct Inner { static short tag; }; };\n'
        'short Nested::Inner::tag = 5;\n'
        'template <class T> struct Box { static T value; };\n'
        'template <class T> T Box<T>::value = T{};\n'
        'template <class T> T var = T{};\n'
        'template <class T> struct Holder { template <class U> static constexpr U slot = U(6); };\n'
        '}\n'
        'const long long* holder_address() { return &Holder<int>::slot<long long>; }\n'
        'namespace outer { namespace { struct Cell { static constexpr short inside_named = 7; }; } }\n'
        'const short* outer_address() { return &outer::Cell::inside_named; }\n'
        'namespace alpha { namespace { struct Cell { static constexpr int small = 8; }; } }\n'
        'namespace beta { namespace { struct Cell { static constexpr short small = 9; }; } }\n'
        'const void* alpha_address() { return &alpha::Cell::small; }\n'
        'const void* beta_address() { return &beta::Cell::small; }\n'
        'namespace named_control { struct Cell { static int small; }; int Cell::small = 10; }\n'
        'const int* control_address() { return &named_control::Cell::small; }\n'
        'int* cell_small_address() { return &Cell::small; }\n'
        'long long* cell_wide_address() { return &Cell::wide; }\n'
        'long long cell_payload_wide() { return Cell::payload.wide; }\n'
        'short* nested_tag_address() { return &Nested::Inner::tag; }\n'
        'int* box_int_address() { return &Box<int>::value; }\n'
        'double* box_double_address() { return &Box<double>::value; }\n'
        'long long* var_address() { return &var<long long>; }\n'
        'const int* control_read() { return control_address(); }\n',
        encoding='ascii',
    )
    return fixture


# Normalized byte-for-byte COFF data names for the anonymous class static member
# fixture above. Pinning the spelling here ensures the ABI check fails on
# compatibility names such as 'Cell::small' or '$hash' recovery, not only on
# drift between FlashCpp and Clang.
ANONYMOUS_CLASS_DATA_SYMBOLS = [
    '??$slot@_J@?$Holder@H@?A0xTU@@2_JB',
    '??$var@_J@?A0xTU@@3_JA',
    '?inside_named@Cell@?A0xTU@outer@@2FB',
    '?payload@Cell@?A0xTU@@2URecord@?A0xTU@@A',
    '?small@Cell@?A0xTU@@2HA',
    '?small@Cell@?A0xTU@alpha@@2HB',
    '?small@Cell@?A0xTU@beta@@2FB',
    '?small@Cell@named_control@@2HA',
    '?tag@Inner@Nested@?A0xTU@@2FA',
    '?value@?$Box@H@?A0xTU@@2HA',
    '?value@?$Box@N@?A0xTU@@2NA',
    '?wide@Cell@?A0xTU@@2_JA',
]


def check_anonymous_class_static_member_canonical(compiler_command, clang_command, nm, tmp):
    # Static data members of classes in unnamed namespaces must spell the same
    # owner chain as Clang/MSVC with the published ?A0x<tu-hash> component, and
    # must be translation-unit local. The hash itself is implementation-defined.
    fixture = anonymous_class_static_member_fixture(tmp, 'anonymous-class-static-member.cpp')
    normalized = {}
    flash_hashes = set()
    passed = True
    for label, command in (('FlashCpp', compiler_command), ('Clang', clang_command)):
        obj = tmp / f'anonymous-class-static-member-{label}.obj'
        result = subprocess.run([*command, '-std=c++20', '-c', fixture, '-o', obj], capture_output=True, text=True)
        if result.returncode:
            print(result.stdout + result.stderr)
            return False
        symbols = anonymous_data_symbols(nm, obj)
        normalized[label] = sorted(ANONYMOUS_NAMESPACE_COMPONENT.sub('?A0xTU@', name) for name in symbols)
        passed &= compare(ANONYMOUS_CLASS_DATA_SYMBOLS, normalized[label], f'anonymous class static data ({label})')
        local_count = 0
        for name, kind in symbols.items():
            if '?A0x' not in name:
                continue
            local_count += 1
            if not kind.islower():
                print(f'{label}: anonymous class static data is not local: {kind} {name}')
                passed = False
            if label == 'FlashCpp':
                flash_hashes.update(ANONYMOUS_NAMESPACE_HASH.findall(name))
        if local_count != 11:
            print(f'{label}: expected 11 anonymous class data symbols, got {local_count}')
            passed = False
    passed &= compare(normalized['Clang'], normalized['FlashCpp'], 'anonymous class static data (canonical COFF)')
    other_fixture = anonymous_class_static_member_fixture(tmp, 'anonymous-class-static-member-other.cpp')
    other_obj = tmp / 'anonymous-class-static-member-other.obj'
    result = subprocess.run([*compiler_command, '-std=c++20', '-c', other_fixture, '-o', other_obj], capture_output=True, text=True)
    if result.returncode:
        print(result.stdout + result.stderr)
        return False
    other_hashes = set()
    for name in anonymous_data_symbols(nm, other_obj):
        other_hashes.update(ANONYMOUS_NAMESPACE_HASH.findall(name))
    if len(flash_hashes) != 1 or len(other_hashes) != 1 or flash_hashes & other_hashes:
        print(f'FlashCpp: translation-unit hashes must differ: {sorted(flash_hashes)} vs {sorted(other_hashes)}')
        passed = False
    return passed


def check_template_template_data_canonical(command, nm, tmp):
    # A variable-template template-template argument publishes its canonical
    # TemplateDeclId and argument link; the MSVC data symbol must use the
    # canonical spelling instead of the compatibility `$hash` fallback.
    fixture = tmp / 'template-template-data-canonical.cpp'
    fixture.write_text(
        'namespace ns {\n'
        'template <template <class> class TT> long long holder = 1;\n'
        'template <class T> struct Wrap { T value; };\n'
        'long long *address() { return &holder<Wrap>; }\n'
        '}\n'
        'int main() { return *ns::address() == 1 ? 0 : 1; }\n',
        encoding='ascii',
    )
    obj = tmp / 'template-template-data-canonical.obj'
    result = subprocess.run([*command, '--fmangling=msvc', '-std=c++20', '-c', fixture, '-o', obj], capture_output=True, text=True)
    if result.returncode:
        print(result.stdout + result.stderr)
        return False
    data_symbols = defined_data_symbols(nm, obj)
    expected = ['??$holder@UWrap@ns@@@ns@@3_JA']
    return compare(expected, data_symbols, 'template-template variable-template data symbol (COFF canonical)')


def check_floating_nttp_data_fallback(command, nm, tmp):
    # A floating non-type variable-template argument still fails canonical
    # value/publication conversion before the MSVC data builder runs. This only
    # checks the compatibility fallback symbol; post-template-scope builder
    # cleanup is covered by the native MsvcManglingCtx unit test.
    fixture = tmp / 'floating-nttp-data-fallback.cpp'
    fixture.write_text(
        'namespace ns {\n'
        'template <double D> long long holder = 1;\n'
        'long long *address() { return &holder<1.5>; }\n'
        '}\n'
        'int main() { return *ns::address() == 1 ? 0 : 1; }\n',
        encoding='ascii',
    )
    obj = tmp / 'floating-nttp-data-fallback.obj'
    result = subprocess.run([*command, '-std=c++20', '-c', fixture, '-o', obj], capture_output=True, text=True)
    if result.returncode:
        print(result.stdout + result.stderr)
        return False
    listing = subprocess.check_output([nm, '--defined-only', obj], text=True)
    data_symbols = []
    for line in listing.splitlines():
        parts = line.split(maxsplit=2)
        if len(parts) == 3 and parts[1] in {'B', 'D', 'R'}:
            data_symbols.append(parts[2])
    if len(data_symbols) != 1 or not re.fullmatch(r'holder\$[0-9a-f]+', data_symbols[0]):
        print(f'floating NTTP data fallback changed: {data_symbols}')
        return False
    return True


def main():
    parser = argparse.ArgumentParser(description='Compare x64 COFF function symbols with pinned Clang/MSVC names.')
    parser.add_argument('corpora', nargs='*', help='Fixture stems from tests/abi_coff (default: all)')
    parser.add_argument('--compiler', type=Path, default=ROOT / 'x64' / 'Sharded' / 'FlashCppMSVC.exe')
    parser.add_argument('--clang', default='clang++')
    parser.add_argument('--nm', default='llvm-nm')
    parser.add_argument('--readobj', default='llvm-readobj')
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
            prefixes = ('??0', '??$', '??1', '??4', '??_D', '??_G', '??_E', '??@')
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
                if stem in DATA_SYMBOL_STEMS:
                    actual = [name + '\n' for name in defined_data_symbols(args.nm, obj)]
                else:
                    actual = [name + '\n' for name in defined_functions(args.nm, obj, special_member_prefixes, set(expected))]
                passed &= compare(expected, actual, f'{stem} ({compiler})')
                # A compiler can emit an unused class's vftable/RTTI even when the
                # reference compiler does not. Allow a per-compiler pin alongside
                # the shared one so those extra externals stay visible and explicit.
                compiler_undefined = fixture.with_suffix(f'.undefined.{compiler.lower()}')
                expected_for_compiler = expected_undefined
                if compiler_undefined.exists():
                    expected_for_compiler = sorted(compiler_undefined.read_text(encoding='ascii').splitlines(keepends=True))
                if expected_for_compiler is not None:
                    listing = subprocess.check_output([args.nm, '--undefined-only', obj], text=True)
                    undefined = sorted(line.split()[-1] + '\n' for line in listing.splitlines())
                    passed &= compare(expected_for_compiler, undefined, f'{stem} undefined ({compiler})')
                call_target_prefixes = CALL_TARGET_PREFIXES.get(stem, ())
                if call_target_prefixes:
                    relocations = subprocess.check_output([args.readobj, '--relocations', obj], text=True)
                    for name in expected:
                        # The operator corpus excludes constructor-template ids.
                        if name.startswith('??$?0') and stem != 'constructor_templates':
                            continue
                        if any(name.startswith(prefix) for prefix in call_target_prefixes) and \
                                f'IMAGE_REL_AMD64_REL32 {name.strip()} ' not in relocations:
                            print(f'{compiler}: missing call relocation to {name.strip()}')
                            passed = False
                if stem == 'long_template_names':
                    passed &= check_long_name_boundary(compiler, command, args.nm, args.readobj, Path(tmp))
                    passed &= check_long_rtti_names(compiler, command, args.nm, Path(tmp))
            print(f'{stem}: checked {len(expected)} decorated COFF functions against Clang')
        if 'callable' in stems:
            passed &= check_anonymous_nested_owner_compatibility([args.compiler.resolve(), '--log-level=1'], args.nm, Path(tmp))
        passed &= check_anonymous_data_canonical(
            [args.compiler.resolve(), '--log-level=1'],
            [args.clang, '--target=x86_64-pc-windows-msvc'],
            args.nm,
            Path(tmp),
        )
        passed &= check_anonymous_class_static_member_canonical(
            [args.compiler.resolve(), '--log-level=1'],
            [args.clang, '--target=x86_64-pc-windows-msvc'],
            args.nm,
            Path(tmp),
        )
        passed &= check_secondary_vtable_compatibility([args.compiler.resolve(), '--log-level=1'], args.nm, Path(tmp))
        passed &= check_nested_destructor_compatibility([args.compiler.resolve(), '--log-level=1'], args.nm, Path(tmp))
        passed &= check_nested_constructor_compatibility([args.compiler.resolve(), '--log-level=1'], args.nm, Path(tmp))
        passed &= check_partial_specialization_nested_destructor_compatibility([args.compiler.resolve(), '--log-level=1'], args.nm, Path(tmp))
        passed &= check_template_template_data_canonical([args.compiler.resolve(), '--log-level=1'], args.nm, Path(tmp))
        passed &= check_floating_nttp_data_fallback([args.compiler.resolve(), '--log-level=1'], args.nm, Path(tmp))
    return 0 if passed else 1


if __name__ == '__main__':
    raise SystemExit(main())
