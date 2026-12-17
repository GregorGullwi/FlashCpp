// Namespace data, static data members and variable templates encode from
// published owner, declaration and argument identity. The two scopes declare
// the same-spelled namespace variables and variable templates with reversed
// declaration groups (where C++ dependencies allow) and mixed native widths,
// structs, templates and aliases. Writes through alias-owned addresses and
// direct names must observe one symbol within a scope while staying isolated
// from the other scope.

namespace forward_scope {
struct Payload {
	long long wide;
	short narrow;
};

int plain_int = 1;
long long plain_wide = 2;
Payload plain_payload = {3, 4};

struct PlainOwner {
	static int small;
	static long long wide;
	static Payload payload;
};

int PlainOwner::small = 5;
long long PlainOwner::wide = 6;
Payload PlainOwner::payload = {7, 8};

template <class T>
struct Tag {
	T value;
};

template <class T>
struct Box {
	static int value;
};

template <class T>
int Box<T>::value = 3;

template <class T>
struct WideHolder {
	static long long wide;
};

template <class T>
long long WideHolder<T>::wide = 10;

template <class T>
struct PayloadHolder {
	static Payload payload;
};

template <class T>
Payload PayloadHolder<T>::payload = {11, 12};

template <class T>
struct Outer {
	template <class U>
	struct Inner {
		static int small;
	};
};

template <class T>
template <class U>
int Outer<T>::Inner<U>::small = 13;

template <class T>
using BoxAlias = Box<T>;

template <class U>
using EarlyInner = typename Outer<int>::template Inner<U>;

template <class T>
long long counter = 15;

template <class T>
struct Vault {
	template <class U>
	static constexpr U member = U(17);
};

template <class T>
using VaultAlias = Vault<T>;

int *box_address() { return &Box<int>::value; }
int *box_alias_address() { return &BoxAlias<short>::value; }
int *early_inner_address() { return &EarlyInner<unsigned long long>::small; }
int *early_inner_short_address() { return &EarlyInner<short>::small; }
int *plain_owner_small_address() { return &PlainOwner::small; }
long long *counter_address() { return &forward_scope::counter<forward_scope::Payload>; }

int mutate_and_check() {
	if (plain_int != 1 || plain_wide != 2 || forward_scope::plain_payload.wide != 3 ||
		forward_scope::plain_payload.narrow != 4) {
		return 1;
	}
	if (*plain_owner_small_address() != 5 || PlainOwner::wide != 6 || PlainOwner::payload.wide != 7 ||
		PlainOwner::payload.narrow != 8) {
		return 2;
	}
	if (Vault<int>::member<short> != 17 || VaultAlias<Payload>::member<long long> != 17 ||
		Vault<Payload>::member<long long> != 17) {
		return 3;
	}

	*box_address() = 21;
	*box_alias_address() = 23;
	*early_inner_address() = 25;
	if (Box<int>::value != 21 || BoxAlias<short>::value != 23 || Box<short>::value != 23) {
		return 4;
	}
	if (EarlyInner<unsigned long long>::small != 25 || Outer<int>::Inner<unsigned long long>::small != 25) {
		return 5;
	}
	*early_inner_short_address() = 27;
	if (EarlyInner<short>::small != 27 || EarlyInner<unsigned long long>::small != 25) {
		return 6;
	}
	WideHolder<Tag<short>>::wide = 31;
	WideHolder<unsigned long long>::wide = 33;
	if (WideHolder<Tag<short>>::wide != 31 || WideHolder<unsigned long long>::wide != 33) {
		return 7;
	}
	PayloadHolder<BoxAlias<int>>::payload.wide = 35;
	PayloadHolder<BoxAlias<int>>::payload.narrow = 36;
	if (PayloadHolder<Box<int>>::payload.wide != 35 || PayloadHolder<Box<int>>::payload.narrow != 36) {
		return 8;
	}
	PlainOwner::payload.wide = 41;
	if (PlainOwner::payload.wide != 41 || PlainOwner::payload.narrow != 8) {
		return 9;
	}
	forward_scope::plain_int = 43;
	if (forward_scope::plain_int != 43 || forward_scope::plain_wide != 2 ||
		forward_scope::plain_payload.wide != 3) {
		return 10;
	}
	if (*counter_address() != 15 || counter<Payload> != 15 || counter<Tag<int>> != 15) {
		return 11;
	}
	if (&counter<Payload> == &counter<Tag<int>>) {
		return 12;
	}
	return 0;
}
}

namespace reverse_scope {
// Declaration groups are ordered in reverse of forward_scope where C++
// dependencies allow, so both parse-order directions must produce the same
// canonical identities.
template <class T>
struct ReverseVault {
	template <class U>
	static constexpr U member = U(37);
};

template <class T>
using VaultAlias = ReverseVault<T>;

template <class T>
long long counter = 35;

template <class T>
struct ReverseOuter {
	template <class U>
	struct Inner {
		static int small;
	};
};

template <class T>
template <class U>
int ReverseOuter<T>::Inner<U>::small = 33;

template <class T>
struct ReverseBox {
	static int value;
};

template <class T>
int ReverseBox<T>::value = 23;

template <class T>
struct ReverseTag {
	T value;
};

template <class T>
using BoxAlias = ReverseBox<T>;

template <class U>
using EarlyInner = typename ReverseOuter<int>::template Inner<U>;

struct Payload {
	long long wide;
	short narrow;
};

template <class T>
struct ReversePayloadHolder {
	static Payload payload;
};

template <class T>
Payload ReversePayloadHolder<T>::payload = {31, 32};

template <class T>
struct ReverseWideHolder {
	static long long wide;
};

template <class T>
long long ReverseWideHolder<T>::wide = 30;

struct ReversePlainOwner {
	static int small;
	static long long wide;
	static Payload payload;
};

int ReversePlainOwner::small = 25;
long long ReversePlainOwner::wide = 26;
Payload ReversePlainOwner::payload = {27, 28};

int plain_int = 21;
long long plain_wide = 22;
Payload plain_payload = {23, 24};

long long *counter_address() { return &reverse_scope::counter<reverse_scope::Payload>; }
int *reverse_box_int_address() { return &ReverseBox<int>::value; }
int *reverse_box_alias_address() { return &BoxAlias<short>::value; }
int *reverse_early_wide_address() { return &EarlyInner<unsigned long long>::small; }
int *reverse_early_short_address() { return &EarlyInner<short>::small; }

int mutate_and_check() {
	if (plain_int != 21 || plain_wide != 22 || reverse_scope::plain_payload.wide != 23 ||
		reverse_scope::plain_payload.narrow != 24) {
		return 11;
	}
	if (ReversePlainOwner::small != 25 || ReversePlainOwner::wide != 26 ||
		ReversePlainOwner::payload.wide != 27 || ReversePlainOwner::payload.narrow != 28) {
		return 12;
	}
	if (ReverseVault<int>::member<short> != 37 || VaultAlias<Payload>::member<long long> != 37 ||
		ReverseVault<Payload>::member<long long> != 37) {
		return 13;
	}

	*reverse_box_int_address() = 201;
	*reverse_box_alias_address() = 203;
	if (ReverseBox<int>::value != 201 || BoxAlias<short>::value != 203 ||
		ReverseBox<short>::value != 203) {
		return 14;
	}
	*reverse_early_wide_address() = 205;
	*reverse_early_short_address() = 207;
	if (ReverseOuter<int>::Inner<unsigned long long>::small != 205 ||
		ReverseOuter<int>::Inner<short>::small != 207) {
		return 15;
	}
	ReverseWideHolder<ReverseTag<short>>::wide = 211;
	ReverseWideHolder<unsigned long long>::wide = 213;
	if (ReverseWideHolder<ReverseTag<short>>::wide != 211 ||
		ReverseWideHolder<unsigned long long>::wide != 213) {
		return 16;
	}
	ReversePayloadHolder<BoxAlias<int>>::payload.wide = 215;
	ReversePayloadHolder<BoxAlias<int>>::payload.narrow = 216;
	if (ReversePayloadHolder<ReverseBox<int>>::payload.wide != 215 ||
		ReversePayloadHolder<ReverseBox<int>>::payload.narrow != 216) {
		return 17;
	}
	ReversePlainOwner::payload.wide = 221;
	if (ReversePlainOwner::payload.wide != 221 || ReversePlainOwner::payload.narrow != 28) {
		return 18;
	}
	reverse_scope::plain_int = 223;
	if (reverse_scope::plain_int != 223 || reverse_scope::plain_wide != 22 ||
		reverse_scope::plain_payload.wide != 23) {
		return 19;
	}
	if (counter<Payload> != 35 || counter<ReverseTag<int>> != 35) {
		return 20;
	}
	if (&counter<Payload> == &counter<ReverseTag<int>>) {
		return 21;
	}
	return 0;
}
}

int main() {
	if (forward_scope::mutate_and_check() != 0) {
		return 1;
	}
	if (reverse_scope::mutate_and_check() != 0) {
		return 2;
	}
	// Both scopes keep their own same-spelled namespace variables, templates
	// and variable templates after the other scope has written its values.
	if (forward_scope::plain_int != 43 || reverse_scope::plain_int != 223 ||
		forward_scope::plain_payload.wide != 3 || reverse_scope::plain_payload.wide != 23) {
		return 3;
	}
	if (forward_scope::Box<int>::value != 21 || reverse_scope::ReverseBox<int>::value != 201) {
		return 4;
	}
	if (forward_scope::counter_address() == reverse_scope::counter_address()) {
		return 5;
	}
	if (*forward_scope::counter_address() != 15 || *reverse_scope::counter_address() != 35) {
		return 6;
	}
	return 0;
}
