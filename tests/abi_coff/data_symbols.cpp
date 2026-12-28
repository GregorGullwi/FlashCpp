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
long long *shadow_holder_global_address() { return &data_abi::shadow_holder<::ShadowAlias>; }


long long *ttp_holder_template_owned_alias_address() { return &data_abi::ttp_holder<data_abi::TtpTemplateOwner<int>::Alias>; }
long long *ttp_holder_template_owned_class_address() { return &data_abi::ttp_holder<data_abi::TtpTemplateOwner<long long>::Inner>; }
long long *ttp_holder_unqualified_template_owned_alias_address() { return &ttp_holder<TtpTemplateOwner<short>::Alias>; }
long long *ttp_holder_nested_template_owned_alias_address() { return &data_abi::ttp_holder<data_abi::TtpTemplateOwner<int>::Inner<char>::Alias>; }
long long *ttp_holder_unqualified_nested_template_owned_alias_address() { return &ttp_holder<TtpTemplateOwner<short>::Inner<char>::Alias>; }
long long *ttp_holder_cross_namespace_nested_alias_address() { return &ttp_holder<ttp_alt::TtpTemplateOwner<int>::Inner<char>::Alias>; }
namespace ttp_alt {
long long *global_qualified_nested_alias_address() { return &data_abi::ttp_holder<::data_abi::TtpTemplateOwner<short>::Inner<short>::Alias>; }
}
}
