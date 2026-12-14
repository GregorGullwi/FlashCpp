// Same-spelled primaries in distinct namespaces must keep their exact
// specializations separate. The qualified spellings use each namespace's own
// published primary and its identity-keyed declaration; the unqualified uses
// name argument shapes that no namespace specializes, so they must fall back to
// the primary rather than a sibling namespace's specialization.
namespace one {
template <class T>
struct Local {
	static constexpr int tag = 0;
};

template <>
struct Local<int> {
	static constexpr int tag = 1;
};

int unqualifiedInOne() {
	return Local<short>::tag;
}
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

int unqualifiedInTwo() {
	return Local<char>::tag;
}
}

// A third declaration with a different native width still resolves to its own
// primary, whichever same-named primary the flat registry saw first.
namespace three {
template <class T>
struct Local {
	static constexpr int tag = 0;
};

template <>
struct Local<unsigned short> {
	static constexpr int tag = 3;
};

int unqualifiedInThree() {
	return Local<float>::tag;
}
}

int main() {
	if (one::Local<int>::tag != 1) {
		return 1;
	}
	if (two::Local<long long>::tag != 2) {
		return 2;
	}
	if (one::unqualifiedInOne() != 0) {
		return 3;
	}
	if (two::unqualifiedInTwo() != 0) {
		return 4;
	}
	if (three::Local<unsigned short>::tag != 3) {
		return 5;
	}
	if (three::unqualifiedInThree() != 0) {
		return 6;
	}
	return 0;
}
