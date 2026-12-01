// Explicit calls to an overloaded static member template must see the concrete
// argument type after substitution of the enclosing function template. A value
// argument has to select the by-value overload, not the pointer overload, for
// small and wide native types alike.
template <class T>
struct Source {
	static T make() {
		return T{};
	}
};

struct Host {
	template <class U>
	static int pick(U) {
		return 0;
	}

	template <class U>
	static int pick(U*) {
		return 1;
	}
};

template <class T>
int run() {
	return Host::template pick<T*>(Source<T*>::make());
}

int main() {
	const int narrow = run<char>();
	const int wide = run<long long>();
	const int floating = run<double>();
	return (narrow == 0 && wide == 0 && floating == 0) ? 0 : 1;
}
