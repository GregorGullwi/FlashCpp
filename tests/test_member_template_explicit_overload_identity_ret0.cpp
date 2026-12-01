// Two explicit member-template overloads with the same template arguments must
// keep separate instantiation identities even when neither is selected by the
// caller's value category. SFINAE in the trailing return type must decide which
// body each call uses instead of both sharing the first body.
struct Tiny {
	char tag() const {
		return 0;
	}
};

struct Wide {
	long long tag() const {
		return 0;
	}
};

template <class T>
struct probe {
	template <class U>
	static auto pick(U* value) -> decltype(value->tag(), bool{}) {
		return true;
	}

	template <class U>
	static auto pick(...) -> bool {
		return false;
	}
};

int main() {
	const bool tiny = probe<short>::pick<Tiny>(nullptr);
	const bool native = probe<long long>::pick<int>(nullptr);
	const bool wide = probe<char>::pick<Wide>(nullptr);
	return (tiny && !native && wide) ? 0 : 1;
}
