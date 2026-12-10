// Regression: sema must infer a ternary result type when a branch applies
// arithmetic to a member whose declared type is an enclosing class template
// parameter and the function itself is a member template. After instantiation,
// the member's legacy type index can still name the dependent parameter; sema
// resolves it through the enclosing function's outer template bindings so the
// usual arithmetic conversions can pick the ternary's result type.
template<class T>
struct DependentBase {
	T base;

	template<auto Value>
	T scaled(short input) const & {
		return Value == nullptr ? base + input : static_cast<T>(-1);
	}

	template<class U>
	T widened(U input) const & {
		return input == 7 ? base + input : static_cast<T>(-1);
	}
};

int main() {
	DependentBase<int> i{35};
	DependentBase<long long> l{35LL};
	DependentBase<short> s{static_cast<short>(35)};

	if (i.scaled<nullptr>(static_cast<short>(7)) != 42) {
		return 1;
	}
	if (l.scaled<nullptr>(static_cast<short>(7)) != 42LL) {
		return 2;
	}
	if (s.scaled<nullptr>(static_cast<short>(7)) != static_cast<short>(42)) {
		return 3;
	}
	if (i.widened<short>(static_cast<short>(7)) != 42) {
		return 4;
	}
	if (l.widened<int>(7) != 42LL) {
		return 5;
	}
	return 0;
}
