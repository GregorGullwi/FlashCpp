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

workdir="$(mktemp -d "${TMPDIR:-/tmp}/flashcpp_abi_data_XXXXXX")"
trap 'rm -rf "$workdir"' EXIT

cat > "$workdir/expected.txt" <<'EOF'
c_linkage_function_pointer
c_linkage_object
explicit_asm_data_symbol
_ZN8data_abi10PlainOwner4wideE
_ZN8data_abi10PlainOwner5smallE
_ZN8data_abi10PlainOwner7payloadE
_ZN8data_abi10plain_wideE
_ZN8data_abi10WideHolderIyE4wideE
_ZN8data_abi11const_arrayE
_ZN8data_abi13PayloadHolderINS_6HolderIiEEE7payloadE
_ZN8data_abi13shadow_holderI11ShadowAliasEE
_ZN8data_abi13plain_payloadE
_ZN8data_abi13plain_pointerE
_ZN8data_abi14volatile_arrayE
_ZN8data_abi16function_pointerE
_ZN8data_abi17pointer_to_matrixE
_ZN8data_abi21member_object_pointerE
_ZN8data_abi23member_function_pointerE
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
_ZN8data_abi6matrixE
_ZN8data_abi6nested7counterIcEE
_ZN8data_abi7counterINS_3TagIsEEEE
_ZN8data_abi7counterINS_7PayloadEEE
_ZN8data_abi7counterIxEE
_ZN8data_abi9plain_intE
_Z14global_ttp_varIN8data_abi7TtpWrapEE
_ZN8data_abi10ttp_binderINS_7TtpWrapENS_7TtpPairIsxEEEE
_ZN8data_abi10ttp_holderINS_7TtpWrapEEE
_ZN8data_abi10ttp_holderINS_7ttp_alt16TtpTemplateOwnerIiE5InnerIcE5AliasEEE
_ZN8data_abi14ttp_two_holderINS_7TtpPairENS1_IsxEENS_7PayloadEEE
_ZN8data_abi17global_ttp_holderINS_7TtpWrapEEE
_ZN8data_abi18ttp_payload_binderINS_7ttp_alt7TtpWrapENS_7PayloadEEE
_ZN8data_abi18ttp_payload_holderINS_7ttp_alt7TtpWrapEEE
_ZN8data_abi8TtpOwner5otherINS_7TtpWrapENS_7PayloadEEE
_ZN8data_abi8TtpOwner6memberINS_7ttp_alt7TtpWrapEEE
_ZN8data_abi8TtpOwner6memberINS_7TtpWrapEEE
_Z14global_ttp_varIN8data_abi12TtpWrapAliasEE
_ZN8data_abi10ttp_binderINS_12TtpWrapAliasENS_7TtpPairIsxEEEE
_ZN8data_abi10ttp_binderINS_13TtpFixedAliasENS_7PayloadEEE
_ZN8data_abi10ttp_holderINS_12TtpWrapAliasEEE
_ZN8data_abi10ttp_holderINS_13TtpClassOwner5InnerEEE
_ZN8data_abi10ttp_holderINS_16TtpTemplateOwnerIiE5AliasEEE
_ZN8data_abi10ttp_holderINS_16TtpTemplateOwnerIiE5InnerIcE5AliasEEE
_ZN8data_abi10ttp_holderINS_16TtpTemplateOwnerIsE5InnerIcE5AliasEEE
_ZN8data_abi10ttp_holderINS_16TtpTemplateOwnerIsE5InnerIsE5AliasEEE
_ZN8data_abi10ttp_holderINS_16TtpTemplateOwnerIsE5AliasEEE
_ZN8data_abi10ttp_holderINS_16TtpTemplateOwnerIxE5InnerEEE
_ZN8data_abi10ttp_holderINS_13TtpAliasOwner5AliasEEE
_ZN8data_abi10ttp_holderINS_15ttp_alias_scope5AliasEEE
_ZN8data_abi10ttp_holderINS_15ttp_alias_scope5inner5AliasEEE
_ZN8data_abi14ttp_two_holderINS_12TtpPairAliasENS_7TtpPairIsxEENS_7PayloadEEE
_ZN8data_abi17global_ttp_holderINS_12TtpWrapAliasEEE
_ZN8data_abi18ttp_payload_binderINS_13ttp_alias_alt12TtpWrapAliasENS_7PayloadEEE
_ZN8data_abi18ttp_payload_holderINS_13ttp_alias_alt12TtpWrapAliasEEE
_ZN8data_abi8TtpOwner5otherINS_12TtpWrapAliasENS_7PayloadEEE
_ZN8data_abi8TtpOwner6memberINS_12TtpWrapAliasEEE
_ZN8data_abi8TtpOwner6memberINS_13ttp_alias_alt12TtpWrapAliasEEE
EOF

data_symbols() {
	nm -g --defined-only "$1" | awk '$2 ~ /^[DdBbRrVv]$/ && ($3 ~ /^_Z/ || $3 ~ /^c_linkage_/ || $3 == "explicit_asm_data_symbol") {print $3}' | sort -u
}

# Anonymous-namespace class data has local (lowercase) ELF binding; include it
# alongside the global corpus by checking name and binding separately.
anonymous_class_data_symbols() {
	nm --defined-only "$1" | awk '$2 ~ /^[DdBbRr]$/ && $3 ~ /12_GLOBAL__N_1/ {print $2, $3}' | sort -k2
}

cat > "$workdir/forward.cpp" <<'EOF'
template <template <class> class TT>
long long global_ttp_var = 29;
template <class T>
struct GlobalShadowWrap {
	T value;
	long long extra;
};
template <class T>
using ShadowAlias = GlobalShadowWrap<T>;

namespace data_abi {

struct Payload {
	long long wide;
	short narrow;
};
template<class T> struct Tag { T value; };
template <class T>
struct LocalShadowWrap {
	T value;
};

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

template <class T>
struct TtpWrap {
	T value;
};
template <class T, class U>
struct TtpPair {
	T first;
	U second;
};
namespace ttp_alt {
template <class T>
struct TtpWrap {
	T value;
};
template <class T>
struct TtpTemplateOwner {
	template <class U>
	using Alias = TtpWrap<T>;
	template <class U>
	struct Inner {
		U value;
		template <class V>
		using Alias = TtpWrap<V>;
	};
};
}

template <template <class> class TT>
long long ttp_holder = 15;
template <template <class> class TT>
Payload ttp_payload_holder = {19, 20};
template <template <class> class TT, class U>
const int ttp_binder = sizeof(TT<U>);
template <template <class> class TT, class U>
const Payload ttp_payload_binder = {22, 23};
template <template <class, class> class TT, class T, class U>
const Payload ttp_two_holder = {24, 25};

struct TtpOwner {
	template <template <class> class TT>
	static constexpr long long member = 26;
	template <template <class> class TT, class U>
	static constexpr U other = U(27);
};
template <template <class> class TT>
long long global_ttp_holder = 28;
template <template <class> class TT>
long long shadow_holder = 30;

struct CallbackOwner {
	int field;
	int method(int);
};
int (*function_pointer)(int) = nullptr;
int CallbackOwner::*member_object_pointer = nullptr;
int (CallbackOwner::*member_function_pointer)(int) = nullptr;
extern const int const_array[3];
const int const_array[3] = {1, 2, 3};
extern volatile int volatile_array[3];
volatile int volatile_array[3] = {1, 2, 3};
extern const int matrix[2][3];
const int matrix[2][3] = {{1, 2, 3}, {4, 5, 6}};
extern const int (*pointer_to_matrix)[3];
const int (*pointer_to_matrix)[3] = nullptr;
extern "C" int c_linkage_object = 9;
extern "C" int (*c_linkage_function_pointer)(int) = nullptr;
int explicit_asm_value __asm__("explicit_asm_data_symbol") = 17;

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

int *function_pointer_address() { return (int*)&data_abi::function_pointer; }

int *member_object_address() { return (int*)&data_abi::member_object_pointer; }

int *member_function_address() { return (int*)&data_abi::member_function_pointer; }

int *const_array_address() { return (int*)data_abi::const_array; }

int *volatile_array_address() { return (int*)data_abi::volatile_array; }

int *matrix_address() { return (int*)data_abi::matrix; }

int *pointer_to_matrix_address() { return (int*)&data_abi::pointer_to_matrix; }

int *c_linkage_object_address() { return &data_abi::c_linkage_object; }

int *c_linkage_function_pointer_address() { return (int*)&data_abi::c_linkage_function_pointer; }

int *explicit_asm_address() { return &data_abi::explicit_asm_value; }

long long *ttp_holder_address() { return &data_abi::ttp_holder<TtpWrap>; }

Payload *ttp_payload_holder_address() { return &data_abi::ttp_payload_holder<data_abi::ttp_alt::TtpWrap>; }

const int *ttp_binder_address() { return &data_abi::ttp_binder<TtpWrap, data_abi::TtpPair<short, long long>>; }

const Payload *ttp_payload_binder_address() { return &data_abi::ttp_payload_binder<data_abi::ttp_alt::TtpWrap, Payload>; }

const Payload *ttp_two_holder_address() { return &data_abi::ttp_two_holder<TtpPair, data_abi::TtpPair<short, long long>, Payload>; }

const long long *ttp_owner_member_address() { return &data_abi::TtpOwner::member<TtpWrap>; }

const long long *ttp_owner_member_alt_address() { return &data_abi::TtpOwner::member<data_abi::ttp_alt::TtpWrap>; }

const Payload *ttp_owner_other_address() { return &data_abi::TtpOwner::other<TtpWrap, Payload>; }

long long *global_ttp_holder_address() { return &data_abi::global_ttp_holder<TtpWrap>; }

template <class T>
using ShadowAlias = LocalShadowWrap<T>;
template <class T>
using TtpWrapAlias = TtpWrap<T>;
template <class T, class U>
using TtpPairAlias = TtpPair<T, U>;
namespace ttp_alias_alt {
template <class T>
using TtpWrapAlias = TtpWrap<T>;
}
namespace ttp_alias_scope {
template <class T>
struct Wrap {
	T value;
};
template <class T>
using Alias = Wrap<T>;
namespace inner {
template <class T>
struct Wrap {
	T value;
	long long extra;
};
template <class T>
using Alias = Wrap<T>;
}
}
template <class T>
using TtpFixedAlias = TtpWrap<long long>;
struct TtpAliasOwner {
	template <class T>
	using Alias = TtpWrap<T>;
};
struct TtpClassOwner {
	template <class T>
	struct Inner {
		T value;
	};
};
template <class T>
struct TtpTemplateOwner {
	template <class U>
	using Alias = TtpPair<T, U>;
	template <class U>
	struct Inner {
		U value;
		template <class V>
		using Alias = TtpPair<V, V>;
	};
};

long long *global_ttp_var_address() { return &global_ttp_var<TtpWrap>; }

long long *global_ttp_var_alias_address() { return &global_ttp_var<TtpWrapAlias>; }

long long *ttp_holder_alias_address() { return &data_abi::ttp_holder<TtpWrapAlias>; }

Payload *ttp_payload_holder_alias_address() { return &data_abi::ttp_payload_holder<data_abi::ttp_alias_alt::TtpWrapAlias>; }

const int *ttp_binder_alias_address() { return &data_abi::ttp_binder<TtpWrapAlias, data_abi::TtpPair<short, long long>>; }

const Payload *ttp_payload_binder_alias_address() { return &data_abi::ttp_payload_binder<data_abi::ttp_alias_alt::TtpWrapAlias, Payload>; }

const Payload *ttp_two_holder_alias_address() { return &data_abi::ttp_two_holder<TtpPairAlias, data_abi::TtpPair<short, long long>, Payload>; }

const long long *ttp_owner_member_alias_address() { return &data_abi::TtpOwner::member<TtpWrapAlias>; }

const long long *ttp_owner_member_alt_alias_address() { return &data_abi::TtpOwner::member<data_abi::ttp_alias_alt::TtpWrapAlias>; }

const Payload *ttp_owner_other_alias_address() { return &data_abi::TtpOwner::other<TtpWrapAlias, Payload>; }

long long *global_ttp_holder_alias_address() { return &data_abi::global_ttp_holder<TtpWrapAlias>; }

long long *ttp_holder_scope_alias_address() { return &data_abi::ttp_holder<data_abi::ttp_alias_scope::Alias>; }

long long *ttp_holder_inner_alias_address() { return &data_abi::ttp_holder<data_abi::ttp_alias_scope::inner::Alias>; }

const int *ttp_binder_fixed_alias_address() { return &data_abi::ttp_binder<TtpFixedAlias, Payload>; }

long long *ttp_holder_member_alias_address() { return &data_abi::ttp_holder<data_abi::TtpAliasOwner::Alias>; }
long long *ttp_holder_class_member_address() { return &data_abi::ttp_holder<data_abi::TtpClassOwner::Inner>; }
long long *ttp_holder_template_owned_alias_address() { return &data_abi::ttp_holder<data_abi::TtpTemplateOwner<int>::Alias>; }
long long *ttp_holder_template_owned_class_address() { return &data_abi::ttp_holder<data_abi::TtpTemplateOwner<long long>::Inner>; }
long long *ttp_holder_unqualified_template_owned_alias_address() { return &ttp_holder<TtpTemplateOwner<short>::Alias>; }
long long *ttp_holder_nested_template_owned_alias_address() { return &data_abi::ttp_holder<data_abi::TtpTemplateOwner<int>::Inner<char>::Alias>; }
long long *ttp_holder_unqualified_nested_template_owned_alias_address() { return &ttp_holder<TtpTemplateOwner<short>::Inner<char>::Alias>; }
long long *ttp_holder_cross_namespace_nested_alias_address() { return &ttp_holder<ttp_alt::TtpTemplateOwner<int>::Inner<char>::Alias>; }
namespace ttp_alt {
long long *global_qualified_nested_alias_address() { return &data_abi::ttp_holder<::data_abi::TtpTemplateOwner<short>::Inner<short>::Alias>; }
}
long long *shadow_holder_global_address() { return &data_abi::shadow_holder<::ShadowAlias>; }

}
EOF

cat > "$workdir/reversed.cpp" <<'EOF'
template <template <class> class TT>
long long global_ttp_var = 29;
template <class T>
struct GlobalShadowWrap {
	T value;
	long long extra;
};
template <class T>
using ShadowAlias = GlobalShadowWrap<T>;

namespace data_abi {

struct CallbackOwner {
	int field;
	int method(int);
};
int (*function_pointer)(int) = nullptr;
int CallbackOwner::*member_object_pointer = nullptr;
int (CallbackOwner::*member_function_pointer)(int) = nullptr;
extern const int const_array[3];
const int const_array[3] = {1, 2, 3};
extern volatile int volatile_array[3];
volatile int volatile_array[3] = {1, 2, 3};
extern const int matrix[2][3];
const int matrix[2][3] = {{1, 2, 3}, {4, 5, 6}};
extern const int (*pointer_to_matrix)[3];
const int (*pointer_to_matrix)[3] = nullptr;
extern "C" int c_linkage_object = 9;
extern "C" int (*c_linkage_function_pointer)(int) = nullptr;
int explicit_asm_value __asm__("explicit_asm_data_symbol") = 17;

template<class T> struct Vault {
	template<class U> static constexpr U member = U(17);
};
template<class T> using VaultAlias = Vault<T>;

template<class T> long long counter = 15;
namespace nested {
template<class T> long long counter = 16;
}

template<class T> struct Outer {
	template<class U> struct Inner {
		static int small;
	};
};
template<class T> template<class U> int Outer<T>::Inner<U>::small = 13;

template<class T> struct Holder {
	static int small;
};
template<class T> int Holder<T>::small = 9;

struct Payload {
	long long wide;
	short narrow;
};
template<class T> struct Tag { T value; };
namespace ttp_alt {
template <class T>
struct TtpWrap {
	T value;
};
template <class T>
struct TtpTemplateOwner {
	template <class U>
	using Alias = TtpWrap<T>;
	template <class U>
	struct Inner {
		U value;
		template <class V>
		using Alias = TtpWrap<V>;
	};
};
}
template <class T, class U>
struct TtpPair {
	T first;
	U second;
};
template <class T>
struct LocalShadowWrap {
	T value;
};
template <class T>
struct TtpWrap {
	T value;
};

template <class T>
using ShadowAlias = LocalShadowWrap<T>;
template <class T>
using TtpWrapAlias = TtpWrap<T>;
template <class T, class U>
using TtpPairAlias = TtpPair<T, U>;
namespace ttp_alias_alt {
template <class T>
using TtpWrapAlias = TtpWrap<T>;
}
namespace ttp_alias_scope {
template <class T>
struct Wrap {
	T value;
};
template <class T>
using Alias = Wrap<T>;
namespace inner {
template <class T>
struct Wrap {
	T value;
	long long extra;
};
template <class T>
using Alias = Wrap<T>;
}
}
template <class T>
using TtpFixedAlias = TtpWrap<long long>;
struct TtpAliasOwner {
	template <class T>
	using Alias = TtpWrap<T>;
};
struct TtpClassOwner {
	template <class T>
	struct Inner {
		T value;
	};
};
template <class T>
struct TtpTemplateOwner {
	template <class U>
	using Alias = TtpPair<T, U>;
	template <class U>
	struct Inner {
		U value;
		template <class V>
		using Alias = TtpPair<V, V>;
	};
};

template <template <class> class TT>
long long global_ttp_holder = 28;
template <template <class> class TT>
long long shadow_holder = 30;
struct TtpOwner {
	template <template <class> class TT, class U>
	static constexpr U other = U(27);
	template <template <class> class TT>
	static constexpr long long member = 26;
};
template <template <class, class> class TT, class T, class U>
const Payload ttp_two_holder = {24, 25};
template <template <class> class TT, class U>
const Payload ttp_payload_binder = {22, 23};
template <template <class> class TT, class U>
const int ttp_binder = sizeof(TT<U>);
template <template <class> class TT>
Payload ttp_payload_holder = {19, 20};
template <template <class> class TT>
long long ttp_holder = 15;


template<class T> struct Box {
	static int value;
};
template<class T> int Box<T>::value = 3;

template<class T> using HolderAlias = Holder<T>;
template<class U> using Early = typename Outer<int>::template Inner<U>;

template<class T> struct PayloadHolder {
	static Payload payload;
};
template<class T> Payload PayloadHolder<T>::payload = {11, 12};

template<class T> struct WideHolder {
	static long long wide;
};
template<class T> long long WideHolder<T>::wide = 10;

struct PlainOwner {
	static int small;
	static long long wide;
	static Payload payload;
};
int PlainOwner::small = 5;
long long PlainOwner::wide = 6;
Payload PlainOwner::payload = {7, 8};

int plain_int = 1;
long long plain_wide = 2;
Payload plain_payload = {3, 4};
int *plain_pointer = nullptr;

int *explicit_asm_address() { return &data_abi::explicit_asm_value; }

long long *global_ttp_var_address() { return &global_ttp_var<TtpWrap>; }

long long *global_ttp_var_alias_address() { return &global_ttp_var<TtpWrapAlias>; }

long long *ttp_holder_alias_address() { return &data_abi::ttp_holder<TtpWrapAlias>; }

Payload *ttp_payload_holder_alias_address() { return &data_abi::ttp_payload_holder<data_abi::ttp_alias_alt::TtpWrapAlias>; }

const int *ttp_binder_alias_address() { return &data_abi::ttp_binder<TtpWrapAlias, data_abi::TtpPair<short, long long>>; }

const Payload *ttp_payload_binder_alias_address() { return &data_abi::ttp_payload_binder<data_abi::ttp_alias_alt::TtpWrapAlias, Payload>; }

const Payload *ttp_two_holder_alias_address() { return &data_abi::ttp_two_holder<TtpPairAlias, data_abi::TtpPair<short, long long>, Payload>; }

const long long *ttp_owner_member_alias_address() { return &data_abi::TtpOwner::member<TtpWrapAlias>; }

const long long *ttp_owner_member_alt_alias_address() { return &data_abi::TtpOwner::member<data_abi::ttp_alias_alt::TtpWrapAlias>; }

const Payload *ttp_owner_other_alias_address() { return &data_abi::TtpOwner::other<TtpWrapAlias, Payload>; }

long long *global_ttp_holder_alias_address() { return &data_abi::global_ttp_holder<TtpWrapAlias>; }

long long *ttp_holder_scope_alias_address() { return &data_abi::ttp_holder<data_abi::ttp_alias_scope::Alias>; }

long long *ttp_holder_inner_alias_address() { return &data_abi::ttp_holder<data_abi::ttp_alias_scope::inner::Alias>; }

const int *ttp_binder_fixed_alias_address() { return &data_abi::ttp_binder<TtpFixedAlias, Payload>; }

long long *ttp_holder_member_alias_address() { return &data_abi::ttp_holder<data_abi::TtpAliasOwner::Alias>; }
long long *ttp_holder_class_member_address() { return &data_abi::ttp_holder<data_abi::TtpClassOwner::Inner>; }
long long *ttp_holder_template_owned_alias_address() { return &data_abi::ttp_holder<data_abi::TtpTemplateOwner<int>::Alias>; }
long long *ttp_holder_template_owned_class_address() { return &data_abi::ttp_holder<data_abi::TtpTemplateOwner<long long>::Inner>; }
long long *ttp_holder_unqualified_template_owned_alias_address() { return &ttp_holder<TtpTemplateOwner<short>::Alias>; }
long long *ttp_holder_nested_template_owned_alias_address() { return &data_abi::ttp_holder<data_abi::TtpTemplateOwner<int>::Inner<char>::Alias>; }
long long *ttp_holder_unqualified_nested_template_owned_alias_address() { return &ttp_holder<TtpTemplateOwner<short>::Inner<char>::Alias>; }
long long *ttp_holder_cross_namespace_nested_alias_address() { return &ttp_holder<ttp_alt::TtpTemplateOwner<int>::Inner<char>::Alias>; }
namespace ttp_alt {
long long *global_qualified_nested_alias_address() { return &data_abi::ttp_holder<::data_abi::TtpTemplateOwner<short>::Inner<short>::Alias>; }
}
long long *shadow_holder_global_address() { return &data_abi::shadow_holder<::ShadowAlias>; }

long long *global_ttp_holder_address() { return &data_abi::global_ttp_holder<TtpWrap>; }

const Payload *ttp_owner_other_address() { return &data_abi::TtpOwner::other<TtpWrap, Payload>; }

const long long *ttp_owner_member_alt_address() { return &data_abi::TtpOwner::member<data_abi::ttp_alt::TtpWrap>; }

const long long *ttp_owner_member_address() { return &data_abi::TtpOwner::member<TtpWrap>; }

const Payload *ttp_two_holder_address() { return &data_abi::ttp_two_holder<TtpPair, data_abi::TtpPair<short, long long>, Payload>; }

const Payload *ttp_payload_binder_address() { return &data_abi::ttp_payload_binder<data_abi::ttp_alt::TtpWrap, Payload>; }

const int *ttp_binder_address() { return &data_abi::ttp_binder<TtpWrap, data_abi::TtpPair<short, long long>>; }

Payload *ttp_payload_holder_address() { return &data_abi::ttp_payload_holder<data_abi::ttp_alt::TtpWrap>; }

long long *ttp_holder_address() { return &data_abi::ttp_holder<TtpWrap>; }

int *c_linkage_function_pointer_address() { return (int*)&data_abi::c_linkage_function_pointer; }

int *c_linkage_object_address() { return &data_abi::c_linkage_object; }

int *pointer_to_matrix_address() { return (int*)&data_abi::pointer_to_matrix; }

int *matrix_address() { return (int*)data_abi::matrix; }

int *volatile_array_address() { return (int*)data_abi::volatile_array; }

int *const_array_address() { return (int*)data_abi::const_array; }

int *member_function_address() { return (int*)&data_abi::member_function_pointer; }

int *member_object_address() { return (int*)&data_abi::member_object_pointer; }

int *function_pointer_address() { return (int*)&data_abi::function_pointer; }

const long long *vault_alias_member_address() { return &data_abi::VaultAlias<Payload>::member<long long>; }

const short *vault_member_address() { return &data_abi::Vault<int>::member<short>; }

long long *nested_counter_address() { return &data_abi::nested::counter<char>; }

long long *counter_tag_address() { return &data_abi::counter<data_abi::Tag<short>>; }

long long *counter_payload_address() { return &data_abi::counter<Payload>; }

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

cat > "$workdir/anonymous_class.cpp" <<'EOF'
namespace {
struct Record {
	long long wide;
	short narrow;
};
struct Cell {
	static int small;
	static long long wide;
	static Record payload;
};
int Cell::small = 1;
long long Cell::wide = 2;
Record Cell::payload = {3, 4};
template <class T> struct Box {
	static T value;
};
template <class T> T Box<T>::value = T{};
template <class T> T var = T{};
}
namespace outer {
namespace {
struct Cell {
	static constexpr short inside_named = 7;
};
}
}
const short* outer_address() { return &outer::Cell::inside_named; }
int* cell_small_address() { return &Cell::small; }
long long* cell_wide_address() { return &Cell::wide; }
long long cell_payload_wide() { return Cell::payload.wide; }
int* box_int_address() { return &Box<int>::value; }
double* box_double_address() { return &Box<double>::value; }
long long* var_address() { return &var<long long>; }
EOF

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/anonymous_class.cpp" -o "$workdir/anonymous_class-flash.o" >/dev/null
"$CXX" -std=c++20 -c "$workdir/anonymous_class.cpp" -o "$workdir/anonymous_class-clang.o"
anonymous_class_data_symbols "$workdir/anonymous_class-clang.o" | awk '{print $2}' > "$workdir/anonymous-class-clang.txt"
anonymous_class_data_symbols "$workdir/anonymous_class-flash.o" | awk '{print $2}' > "$workdir/anonymous-class-flash.txt"
if ! diff -u "$workdir/anonymous-class-clang.txt" "$workdir/anonymous-class-flash.txt"; then
	echo "FlashCpp anonymous-namespace class data symbols differ from clang" >&2
	exit 1
fi
if [ "$(wc -l < "$workdir/anonymous-class-flash.txt")" -ne 7 ]; then
	echo "expected 7 anonymous-namespace class data symbols" >&2
	exit 1
fi
if anonymous_class_data_symbols "$workdir/anonymous_class-flash.o" | grep -q '^[A-Z]'; then
	echo "FlashCpp anonymous-namespace class data is not local" >&2
	exit 1
fi

echo "Itanium anonymous-namespace class data corpus: $(wc -l < "$workdir/anonymous-class-flash.txt") local symbols match clang"

cat > "$workdir/expected-anonymous-nested.txt" <<'EOF'
_ZN12_GLOBAL__N_112_GLOBAL__N_19InnerAnon5Inner3tagE
_ZN12_GLOBAL__N_14WrapIxE5Inner3tagE
_ZN12_GLOBAL__N_16Nested5Inner3tagE
_ZN12_GLOBAL__N_16Nested5Inner4Leaf8leaf_tagE
_ZN12_GLOBAL__N_16Nested5Inner4wideE
_ZN12_GLOBAL__N_16Nested7payloadE
_ZN4beta12_GLOBAL__N_14Cell5Inner3tagE
_ZN5alpha12_GLOBAL__N_14Cell5Inner3tagE
_ZN5outer12_GLOBAL__N_116NamedScopeNested5Inner3tagE
EOF

anonymous_nested_data_symbols() {
	nm --defined-only "$1" | awk '$2 ~ /^[DdBbRr]$/ && $3 ~ /12_GLOBAL__N_1/ {print $2, $3}' | sort -k2
}

cat > "$workdir/anonymous_nested_forward.cpp" <<'EOF'
namespace {
struct Record {
	long long wide;
	short narrow;
};
struct Nested {
	static Record payload;
	struct Inner {
		static int tag;
		static long long wide;
		struct Leaf {
			static short leaf_tag;
		};
	};
};
Record Nested::payload = {3, 4};
int Nested::Inner::tag = 5;
long long Nested::Inner::wide = 6;
short Nested::Inner::Leaf::leaf_tag = 7;
namespace {
struct InnerAnon {
	struct Inner {
		static long long tag;
	};
};
long long InnerAnon::Inner::tag = 8;
}
template <class T>
struct Wrap {
	struct Inner {
		static int tag;
	};
};
template <class T>
int Wrap<T>::Inner::tag = 9;
}
namespace outer {
namespace {
struct NamedScopeNested {
	struct Inner {
		static constexpr int tag = 10;
	};
};
}
}
namespace alpha {
namespace {
struct Cell {
	struct Inner {
		static constexpr int tag = 11;
	};
};
}
}
namespace beta {
namespace {
struct Cell {
	struct Inner {
		static constexpr int tag = 12;
	};
};
}
}
int* nested_tag_address() { return &Nested::Inner::tag; }
long long* nested_wide_address() { return &Nested::Inner::wide; }
short* nested_leaf_address() { return &Nested::Inner::Leaf::leaf_tag; }
long long nested_payload_wide() { return Nested::payload.wide; }
long long* inner_anon_address() { return &InnerAnon::Inner::tag; }
int* wrap_nested_address() { return &Wrap<long long>::Inner::tag; }
int outer_nested_use() { const int& r = outer::NamedScopeNested::Inner::tag; return r; }
int alpha_nested_use() { const int& r = alpha::Cell::Inner::tag; return r; }
int beta_nested_use() { const int& r = beta::Cell::Inner::tag; return r; }
EOF

cat > "$workdir/anonymous_nested_reversed.cpp" <<'EOF'
int* nested_tag_address();
long long* nested_wide_address();
short* nested_leaf_address();
long long nested_payload_wide();
long long* inner_anon_address();
int* wrap_nested_address();
int outer_nested_use();
int alpha_nested_use();
int beta_nested_use();
namespace beta {
namespace {
struct Cell {
	struct Inner {
		static constexpr int tag = 12;
	};
};
}
}
namespace alpha {
namespace {
struct Cell {
	struct Inner {
		static constexpr int tag = 11;
	};
};
}
}
namespace outer {
namespace {
struct NamedScopeNested {
	struct Inner {
		static constexpr int tag = 10;
	};
};
}
}
namespace {
template <class T>
struct Wrap {
	struct Inner {
		static int tag;
	};
};
template <class T>
int Wrap<T>::Inner::tag = 9;
namespace {
struct InnerAnon {
	struct Inner {
		static long long tag;
	};
};
long long InnerAnon::Inner::tag = 8;
}
struct Record {
	long long wide;
	short narrow;
};
struct Nested {
	struct Inner {
		struct Leaf {
			static short leaf_tag;
		};
		static long long wide;
		static int tag;
	};
	static Record payload;
};
short Nested::Inner::Leaf::leaf_tag = 7;
long long Nested::Inner::wide = 6;
int Nested::Inner::tag = 5;
Record Nested::payload = {3, 4};
}
int beta_nested_use() { const int& r = beta::Cell::Inner::tag; return r; }
int alpha_nested_use() { const int& r = alpha::Cell::Inner::tag; return r; }
int outer_nested_use() { const int& r = outer::NamedScopeNested::Inner::tag; return r; }
int* wrap_nested_address() { return &Wrap<long long>::Inner::tag; }
long long* inner_anon_address() { return &InnerAnon::Inner::tag; }
long long nested_payload_wide() { return Nested::payload.wide; }
short* nested_leaf_address() { return &Nested::Inner::Leaf::leaf_tag; }
long long* nested_wide_address() { return &Nested::Inner::wide; }
int* nested_tag_address() { return &Nested::Inner::tag; }
EOF

sort -u "$workdir/expected-anonymous-nested.txt" > "$workdir/expected-anonymous-nested.sorted.txt"
for variant in forward reversed; do
	"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/anonymous_nested_$variant.cpp" -o "$workdir/anonymous_nested_${variant}-flash.o" >/dev/null
	"$CXX" --target=x86_64-unknown-linux-gnu -std=c++20 -c "$workdir/anonymous_nested_$variant.cpp" -o "$workdir/anonymous_nested_${variant}-clang.o"
	anonymous_nested_data_symbols "$workdir/anonymous_nested_${variant}-clang.o" | awk '{print $2}' > "$workdir/anonymous-nested-clang-$variant.txt"
	anonymous_nested_data_symbols "$workdir/anonymous_nested_${variant}-flash.o" | awk '{print $2}' > "$workdir/anonymous-nested-flash-$variant.txt"
	if ! diff -u "$workdir/expected-anonymous-nested.sorted.txt" "$workdir/anonymous-nested-clang-$variant.txt"; then
		echo "clang output drifted from the recorded anonymous nested data-symbol corpus ($variant)" >&2
		exit 1
	fi
	if ! diff -u "$workdir/expected-anonymous-nested.sorted.txt" "$workdir/anonymous-nested-flash-$variant.txt"; then
		echo "FlashCpp anonymous nested data symbols differ from clang byte-for-byte ($variant)" >&2
		exit 1
	fi
	if anonymous_nested_data_symbols "$workdir/anonymous_nested_${variant}-flash.o" | grep -q '^[A-Z]'; then
		echo "FlashCpp anonymous nested class data is not local ($variant)" >&2
		exit 1
	fi
done

echo "Itanium anonymous-nested class data corpus: $(wc -l < "$workdir/expected-anonymous-nested.sorted.txt") local symbols match clang in both declaration orders"
