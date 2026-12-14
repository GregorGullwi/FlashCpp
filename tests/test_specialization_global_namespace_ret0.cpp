// Global-namespace exact specializations and named-namespace ones keep distinct
// primaries and distinct exact specializations. The global primary is published
// through the global namespace owner so its declaration can be recovered by
// identity; a same-spelled namespace primary without a specialization must not
// borrow the global declaration.
template <class T>
struct GlobalOnly {
	static constexpr int tag = 0;
};

template <>
struct GlobalOnly<int> {
	static constexpr int tag = 1;
};

namespace ns {
template <class T>
struct NsOnly {
	static constexpr int tag = 2;
};

template <>
struct NsOnly<long long> {
	static constexpr int tag = 3;
};

template <class T>
struct GlobalOnly {
	static constexpr int tag = 4;
};

int qualifiedTag() {
	return ns::GlobalOnly<short>::tag;
}
}

int main() {
	if (GlobalOnly<int>::tag != 1) {
		return 1;
	}
	if (GlobalOnly<long long>::tag != 0) {
		return 2;
	}
	if (ns::NsOnly<long long>::tag != 3) {
		return 3;
	}
	if (ns::NsOnly<int>::tag != 2) {
		return 4;
	}
	if (ns::GlobalOnly<int>::tag != 4) {
		return 5;
	}
	if (ns::qualifiedTag() != 4) {
		return 6;
	}
	return 0;
}
