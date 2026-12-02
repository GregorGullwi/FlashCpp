namespace N {
	struct Tiny {
		unsigned char value;
	};
	struct Wide {
		unsigned long long high;
		unsigned char low;
	};

	// The dependent unqualified `probe(T{})` has no ordinary lookup result at
	// the template definition; both overloads are found only by ADL at the
	// point of instantiation, after this template is parsed.
	template <typename T>
	struct Box {
		static constexpr int value = probe(T{});
	};

	constexpr int probe(Tiny) {
		return 11;
	}
	constexpr int probe(Wide) {
		return 37;
	}
}

// A global-namespace associated class exercises the same ADL-only path without
// an enclosing namespace, with a third native width.
struct GlobalTag {
	unsigned short value;
};

template <typename T>
struct GlobalBox {
	static constexpr int value = probe(T{});
};

constexpr int probe(GlobalTag) {
	return 7;
}

int main() {
	return N::Box<N::Tiny>::value + N::Box<N::Wide>::value + GlobalBox<GlobalTag>::value;
}
