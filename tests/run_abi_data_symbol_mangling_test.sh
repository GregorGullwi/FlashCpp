#!/usr/bin/env bash
# Byte-for-byte Itanium ABI corpus for namespace, static-member, alias-owned,
# unmaterialized-owner and variable-template data symbols. FlashCpp and clang++
# must emit the same defined object symbols for both declaration orders, and no
# proprietary $hash spelling may reach a symbol.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
FLASHCPP="${1:-$REPO_ROOT/x64/Debug/FlashCpp}"
CXX="${CXX:-clang++}"

workdir="$(mktemp -d /tmp/opencode/flashcpp_abi_data_XXXXXX)"
trap 'rm -rf "$workdir"' EXIT

cat > "$workdir/expected.txt" <<'EOF'
_ZN8data_abi10PlainOwner4wideE
_ZN8data_abi10PlainOwner5smallE
_ZN8data_abi10PlainOwner7payloadE
_ZN8data_abi10plain_wideE
_ZN8data_abi10WideHolderIyE4wideE
_ZN8data_abi13PayloadHolderINS_6HolderIiEEE7payloadE
_ZN8data_abi13plain_payloadE
_ZN8data_abi13plain_pointerE
_ZN8data_abi3BoxIiE5valueE
_ZN8data_abi5OuterIiE5InnerIsE5smallE
_ZN8data_abi5OuterIiE5InnerIyE5smallE
_ZN8data_abi5VaultIiE6memberIsEE
_ZN8data_abi5VaultINS_7PayloadEE6memberIxEE
_ZN8data_abi6HolderIiE5smallE
_ZN8data_abi6HolderINS_3TagIsEEE5smallE
_ZN8data_abi6HolderINS_7PayloadEE5smallE
_ZN8data_abi6HolderIsE5smallE
_ZN8data_abi6HolderIxE5smallE
_ZN8data_abi6nested7counterIcEE
_ZN8data_abi7counterINS_3TagIsEEEE
_ZN8data_abi7counterINS_7PayloadEEE
_ZN8data_abi7counterIxEE
_ZN8data_abi9plain_intE
EOF

data_symbols() {
	nm -g --defined-only "$1" | awk '$2 ~ /^[DdBbRrVv]$/ && $3 ~ /^_Z/ {print $3}' | sort -u
}

write_fixture() {
	local path="$1"
	local reverse="$2"
	cat > "$path" <<'EOF'
namespace data_abi {
struct Payload {
	long long wide;
	short narrow;
};
template<class T> struct Tag { T value; };
template<class T> struct Box {
	static int value;
};
template<class T> int Box<T>::value = 3;

int plain_int = 1;
long long plain_wide = 2;
Payload plain_payload = {3, 4};
int *plain_pointer = nullptr;

struct PlainOwner {
	static int small;
	static long long wide;
	static Payload payload;
};
int PlainOwner::small = 5;
long long PlainOwner::wide = 6;
Payload PlainOwner::payload = {7, 8};

template<class T> struct Holder {
	static int small;
};
template<class T> int Holder<T>::small = 9;

template<class T> struct WideHolder {
	static long long wide;
};
template<class T> long long WideHolder<T>::wide = 10;

template<class T> struct PayloadHolder {
	static Payload payload;
};
template<class T> Payload PayloadHolder<T>::payload = {11, 12};

template<class T> struct Outer {
	template<class U> struct Inner {
		static int small;
	};
};
template<class T> template<class U> int Outer<T>::Inner<U>::small = 13;

template<class T> using HolderAlias = Holder<T>;
template<class U> using Early = typename Outer<int>::template Inner<U>;

template<class T> long long counter = 15;
namespace nested {
template<class T> long long counter = 16;
}
template<class T> struct Vault {
	template<class U> static constexpr U member = U(17);
};
template<class T> using VaultAlias = Vault<T>;
EOF
	if [ "$reverse" = "1" ]; then
		cat >> "$path" <<'EOF'
const long long *vault_alias_member_address() { return &data_abi::VaultAlias<Payload>::member<long long>; }
const short *vault_member_address() { return &data_abi::Vault<int>::member<short>; }
long long *nested_counter_address() { return &data_abi::nested::counter<char>; }
long long *counter_payload_address() { return &data_abi::counter<Payload>; }
long long *counter_tag_address() { return &data_abi::counter<data_abi::Tag<short>>; }
long long *counter_address() { return &data_abi::counter<long long>; }
int *early_wide_small_address() { return &data_abi::Early<unsigned long long>::small; }
int *early_short_small_address() { return &data_abi::Early<short>::small; }
int *holder_alias_payload_address() { return &data_abi::HolderAlias<Payload>::small; }
int *holder_alias_small_address() { return &data_abi::HolderAlias<short>::small; }
Payload *payload_holder_address() { return &data_abi::PayloadHolder<Holder<int>>::payload; }
long long *wide_holder_address() { return &data_abi::WideHolder<unsigned long long>::wide; }
int *holder_template_arg_small_address() { return &data_abi::Holder<Tag<short>>::small; }
int *holder_payload_arg_small_address() { return &data_abi::Holder<Payload>::small; }
int *holder_wide_arg_small_address() { return &data_abi::Holder<long long>::small; }
int *holder_int_small_address() { return &data_abi::Holder<int>::small; }
int *box_int_value_address() { return &data_abi::Box<int>::value; }
Payload *plain_owner_payload_address() { return &data_abi::PlainOwner::payload; }
long long *plain_owner_wide_address() { return &data_abi::PlainOwner::wide; }
int *plain_owner_small_address() { return &data_abi::PlainOwner::small; }
int *plain_pointer_address() { return data_abi::plain_pointer; }
Payload *plain_payload_address() { return &data_abi::plain_payload; }
long long *plain_wide_address() { return &data_abi::plain_wide; }
int *plain_int_address() { return &data_abi::plain_int; }
}
EOF
	else
		cat >> "$path" <<'EOF'
int *plain_int_address() { return &data_abi::plain_int; }
long long *plain_wide_address() { return &data_abi::plain_wide; }
Payload *plain_payload_address() { return &data_abi::plain_payload; }
int *plain_pointer_address() { return data_abi::plain_pointer; }
int *plain_owner_small_address() { return &data_abi::PlainOwner::small; }
long long *plain_owner_wide_address() { return &data_abi::PlainOwner::wide; }
Payload *plain_owner_payload_address() { return &data_abi::PlainOwner::payload; }
int *box_int_value_address() { return &data_abi::Box<int>::value; }
int *holder_int_small_address() { return &data_abi::Holder<int>::small; }
int *holder_wide_arg_small_address() { return &data_abi::Holder<long long>::small; }
int *holder_payload_arg_small_address() { return &data_abi::Holder<Payload>::small; }
int *holder_template_arg_small_address() { return &data_abi::Holder<Tag<short>>::small; }
long long *wide_holder_address() { return &data_abi::WideHolder<unsigned long long>::wide; }
Payload *payload_holder_address() { return &data_abi::PayloadHolder<Holder<int>>::payload; }
int *holder_alias_small_address() { return &data_abi::HolderAlias<short>::small; }
int *holder_alias_payload_address() { return &data_abi::HolderAlias<Payload>::small; }
int *early_short_small_address() { return &data_abi::Early<short>::small; }
int *early_wide_small_address() { return &data_abi::Early<unsigned long long>::small; }
long long *counter_address() { return &data_abi::counter<long long>; }
long long *counter_payload_address() { return &data_abi::counter<Payload>; }
long long *counter_tag_address() { return &data_abi::counter<data_abi::Tag<short>>; }
long long *nested_counter_address() { return &data_abi::nested::counter<char>; }
const short *vault_member_address() { return &data_abi::Vault<int>::member<short>; }
const long long *vault_alias_member_address() { return &data_abi::VaultAlias<Payload>::member<long long>; }
}
EOF
	fi
}

write_fixture "$workdir/forward.cpp" 0
write_fixture "$workdir/reversed.cpp" 1

for variant in forward reversed; do
	"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/$variant.cpp" -o "$workdir/$variant-flash.o" >/dev/null
	"$CXX" -std=c++20 -c "$workdir/$variant.cpp" -o "$workdir/$variant-clang.o"
	data_symbols "$workdir/$variant-flash.o" > "$workdir/$variant-flash.txt"
	data_symbols "$workdir/$variant-clang.o" > "$workdir/$variant-clang.txt"
	sort -u "$workdir/expected.txt" > "$workdir/expected.sorted.txt"
	if ! diff -u "$workdir/expected.sorted.txt" "$workdir/$variant-clang.txt"; then
		echo "clang output drifted from the recorded data-symbol ABI corpus ($variant)" >&2
		exit 1
	fi
	if ! diff -u "$workdir/expected.sorted.txt" "$workdir/$variant-flash.txt"; then
		echo "FlashCpp data symbols differ from clang byte-for-byte ($variant)" >&2
		exit 1
	fi
	if grep -q '\$' "$workdir/$variant-flash.txt"; then
		echo "FlashCpp emitted a proprietary \$hash data symbol ($variant)" >&2
		exit 1
	fi
done
if ! diff -u "$workdir/forward-flash.txt" "$workdir/reversed-flash.txt"; then
	echo "FlashCpp data symbols depend on declaration order" >&2
	exit 1
fi

echo "Itanium data-symbol ABI corpus: $(wc -l < "$workdir/expected.sorted.txt") symbols match clang in both declaration orders"
