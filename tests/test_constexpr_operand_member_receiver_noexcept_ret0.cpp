// A member-access receiver inside a noexcept query must take its type from
// sema's published expression result. The enclosing member is declared before
// the receiver member, and mixed native widths keep both branches observable.
template <class T>
struct ConstexprOperandInner {
	int safe() const noexcept {
		return static_cast<int>(sizeof(T));
	}

	int risky() const {
		return 0;
	}
};

template <class T>
struct ConstexprOperandOuter {
	int run() const {
		return (noexcept(inner.safe()) ? 4 : 0) +
			   (noexcept(inner.risky()) ? 0 : 6);
	}

	ConstexprOperandInner<T> inner{};
};

int main() {
	const int narrow = ConstexprOperandOuter<int>{}.run();
	const int wide = ConstexprOperandOuter<long>{}.run();

	return narrow == 10 && wide == 10 ? 0 : 1;
}
