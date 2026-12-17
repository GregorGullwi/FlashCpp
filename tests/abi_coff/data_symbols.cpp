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
