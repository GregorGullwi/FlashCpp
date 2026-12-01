// A pack-expanded class head may identify the primary owner, but it must not
// make a definition with a different parameter type adopt the primary's in-class
// declaration. The replay must stay fail-closed and report the unattached body.
template<class T> concept Sized = sizeof(T) != 0;

struct PackHeadCarrier {
	template<class U> struct AddPtr { using type = U*; };
};

template<class... Ts> struct PackHeadMismatchOwner {
	template<class V> int pick(typename PackHeadCarrier::template AddPtr<int>::type) requires Sized<V>;
};

template<class... Ts> template<class V>
int PackHeadMismatchOwner<Ts...>::pick(typename PackHeadCarrier::template AddPtr<long>::type value) requires Sized<V> {
	return sizeof(*value);
}

int main() {
	PackHeadMismatchOwner<char, short> owner;
	int value = 0;
	return owner.pick<int>(&value);
}
