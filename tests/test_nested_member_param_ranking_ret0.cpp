// Two member templates of a nested class template take the enclosing class
// parameters T and U as their first argument. An argument that exactly matches
// U must not be ranked against a conversion to T, and an argument that exactly
// matches T must still pick the T overload. Distinct native widths keep either
// winner observable through the return value.
template <class T>
struct Ranked {
	template <class U>
	struct Box {
		template <class V>
		V select(T, V value) {
			return value + 41;
		}

		template <class V>
		V select(U, V value) {
			return value + 23;
		}
	};
};

int main() {
	Ranked<char>::Box<short> narrow;
	Ranked<long long>::Box<int> wide;
	if (narrow.select(static_cast<short>(7), 1) != 24) {
		return 1;
	}
	if (narrow.select(static_cast<char>(7), 1) != 42) {
		return 2;
	}
	if (wide.select(7, 1) != 24) {
		return 3;
	}
	if (wide.select(7LL, 1) != 42) {
		return 4;
	}
	return 0;
}
