// The two declarations have Equivalent function-template shapes, but their
// template parameter lists do not correspond, so constraint subsumption is
// Unsupported. That is not a determinate reason to prefer either body: the
// call stays ambiguous rather than silently instantiating the first overload.
template <class Owner>
struct Holder {
	template <class T>
	int pick(T value) requires (sizeof(T) > 0) { return 1; }

	template <class T, class Extra = int>
	int pick(T value) requires (sizeof(T) > 0) { return 2; }
};

int main() {
	Holder<short> holder;
	long long value = 7;
	return holder.pick(value) == 1 ? 0 : 1;
}
