// A gated-out flat specialization key must be replaced by a context-owned
// lookup keyed by the published primary TemplateDeclId and canonical argument
// identity. Same-named class templates in distinct namespaces otherwise stamp
// a specialization with the wrong published primary, and selection falls through
// to the primary instead of finding the right declaration. Converted/forwarded
// arguments must still reach one declaration, and partial selection must gate on
// the primary published by each namespace's own partial environment.
namespace one {
template <class T>
struct Local {
	static constexpr int tag = 0;
};

template <>
struct Local<int> {
	static constexpr int tag = 1;
};

template <class T>
struct Shape {
	static constexpr int tag = 0;
};

template <class T>
struct Shape<T*> {
	static constexpr int tag = 3;
};
}

namespace two {
template <class T>
struct Local {
	static constexpr int tag = 0;
};

template <>
struct Local<long long> {
	static constexpr int tag = 2;
};

template <class T>
struct Shape {
	static constexpr int tag = 0;
};

template <class T>
struct Shape<T&> {
	static constexpr int tag = 4;
};
}

// A forwarded unsigned argument still carries its raw signed projection; the
// identity registry must key it by the converted value published against the
// resolved primary, the same key a direct spelling produces.
template <unsigned N>
struct Converted {
	static constexpr int tag = 0;
};

template <>
struct Converted<4294967295u> {
	static constexpr int tag = 7;
};

template <unsigned N>
struct Forwarded {
	using type = Converted<N>;
};

// A struct type argument joins the distinguished native widths.
struct Wide {
	long long big;
	unsigned short small;
};

template <class T>
struct Slot {
	static constexpr int tag = 0;
};

template <>
struct Slot<Wide> {
	static constexpr int tag = 8;
};

int main() {
	if (one::Local<int>::tag != 1) {
		return 1;
	}
	if (two::Local<long long>::tag != 2) {
		return 2;
	}
	if (Forwarded<4294967295u>::type::tag != 7) {
		return 3;
	}
	if (Converted<4294967295u>::tag != 7) {
		return 4;
	}
	if (Slot<Wide>::tag != 8) {
		return 5;
	}
	if (one::Shape<Wide*>::tag != 3) {
		return 6;
	}
	if (two::Shape<int&>::tag != 4) {
		return 7;
	}
	return 0;
}
