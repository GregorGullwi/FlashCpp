// Two distinct structs with the same nested anonymous-union member shape must
// keep their own default member initializers. Canonical group keying must not
// merge the nested union into the enclosing union and reuse the first record's
// initializer for the second one.
struct Payload {
	long long wide;
	short tag;
};

struct First {
	union {
		union {
			int chosen{11};
			long long wide;
		};
		short outer;
	};
	long long guard;
};

struct Second {
	union {
		union {
			int chosen{29};
			long long wide;
		};
		short outer;
	};
	long long guard;
};

constexpr First first_constant{};
constexpr Second second_constant{};

template<class A, class B>
struct Same {
	static constexpr bool value = false;
};

template<class A>
struct Same<A, A> {
	static constexpr bool value = true;
};

template<First Value>
struct FirstTag {
	static constexpr int value = 0;
};

template<>
struct FirstTag<first_constant> {
	static constexpr int value = 1;
};

template<Second Value>
struct SecondTag {
	static constexpr int value = 0;
};

template<>
struct SecondTag<second_constant> {
	static constexpr int value = 2;
};

int main() {
	static_assert(first_constant.chosen == 11);
	static_assert(second_constant.chosen == 29);
	static_assert(FirstTag<First{}>::value == 1);
	static_assert(SecondTag<Second{}>::value == 2);
	static_assert(!Same<FirstTag<first_constant>, SecondTag<second_constant>>::value);

	First first{};
	Second second{};
	if (first.chosen != 11 || second.chosen != 29) {
		return 1;
	}
	first.chosen = 41;
	second.chosen = 37;
	if (first.chosen != 41 || second.chosen != 37) {
		return 2;
	}
	first.guard = 12345678901LL;
	second.guard = 12345678902LL;
	if (first.guard != 12345678901LL || second.guard != 12345678902LL) {
		return 3;
	}
	return 0;
}
