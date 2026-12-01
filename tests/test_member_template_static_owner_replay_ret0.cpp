// An instantiated class owner stays authoritative when its static member
// function template is replayed while substituting an enclosing template body.
// The replayed body must still read the concrete owner's static data member.
template <long long N>
struct Constant {
	static constexpr long long value = N;
};

template <class T>
struct Store {
	static constexpr long long value = T::value;

	template <class U>
	static long long total() {
		return value + static_cast<long long>(sizeof(U));
	}
};

template <class A, class B>
long long evaluate() {
	const bool ordered = Store<A>::value < Store<B>::value;
	const long long sum = Store<A>::template total<B>();
	if (!ordered) {
		return -1;
	}
	return sum == (A::value + static_cast<long long>(sizeof(B))) ? 0 : sum;
}

int main() {
	return evaluate<Constant<3>, Constant<11>>() == 0 ? 0 : 1;
}
