// Same-arity specialization owners and out-of-line static member definitions
// must not depend on declaration or materialization order. Each scope assigns
// values through one specialization and reads them through the other names to
// prove the owners stayed distinct.

namespace first_order {
template <class T>
struct FirstOuter {
	template <class U>
	struct Inner {
		static int value;
	};
};

template <class T>
template <class U>
int FirstOuter<T>::Inner<U>::value = 0;

int *short_address() { return &FirstOuter<int>::Inner<short>::value; }
int *wide_address() { return &FirstOuter<int>::Inner<unsigned long long>::value; }

template <class T>
struct FirstSpecialized {
	static int value;
};

template <>
struct FirstSpecialized<int> {
	static int value;
};

template <>
struct FirstSpecialized<long long> {
	static int value;
};

int FirstSpecialized<int>::value = 11;
int FirstSpecialized<long long>::value = 12;

int check_and_mutate() {
	*short_address() = 31;
	*wide_address() = 33;
	if (FirstOuter<int>::Inner<short>::value != 31 || FirstOuter<int>::Inner<unsigned long long>::value != 33) {
		return 1;
	}
	if (FirstSpecialized<int>::value != 11 || FirstSpecialized<long long>::value != 12) {
		return 2;
	}
	FirstSpecialized<int>::value = 51;
	FirstSpecialized<long long>::value = 52;
	if (FirstSpecialized<int>::value != 51 || FirstSpecialized<long long>::value != 52) {
		return 3;
	}
	return 0;
}

int verify_final() {
	if (FirstOuter<int>::Inner<short>::value != 31 || FirstOuter<int>::Inner<unsigned long long>::value != 33) {
		return 7;
	}
	if (FirstSpecialized<int>::value != 51 || FirstSpecialized<long long>::value != 52) {
		return 8;
	}
	return 0;
}
}

namespace reverse_order {
template <class T>
struct SecondOuter {
	template <class U>
	struct Inner {
		static int value;
	};
};

template <class T>
template <class U>
int SecondOuter<T>::Inner<U>::value = 0;

int *wide_address() { return &SecondOuter<int>::Inner<unsigned long long>::value; }
int *short_address() { return &SecondOuter<int>::Inner<short>::value; }

template <class T>
struct SecondSpecialized {
	static int value;
};

template <>
struct SecondSpecialized<int> {
	static int value;
};

template <>
struct SecondSpecialized<long long> {
	static int value;
};

int SecondSpecialized<long long>::value = 22;
int SecondSpecialized<int>::value = 21;

int check_and_mutate() {
	*wide_address() = 43;
	*short_address() = 41;
	if (SecondOuter<int>::Inner<unsigned long long>::value != 43 || SecondOuter<int>::Inner<short>::value != 41) {
		return 4;
	}
	if (SecondSpecialized<long long>::value != 22 || SecondSpecialized<int>::value != 21) {
		return 5;
	}
	SecondSpecialized<long long>::value = 62;
	SecondSpecialized<int>::value = 61;
	if (SecondSpecialized<long long>::value != 62 || SecondSpecialized<int>::value != 61) {
		return 6;
	}
	return 0;
}

int verify_final() {
	if (SecondOuter<int>::Inner<unsigned long long>::value != 43 || SecondOuter<int>::Inner<short>::value != 41) {
		return 9;
	}
	if (SecondSpecialized<long long>::value != 62 || SecondSpecialized<int>::value != 61) {
		return 10;
	}
	return 0;
}
}

int main() {
	if (first_order::check_and_mutate() != 0) {
		return 1;
	}
	if (reverse_order::check_and_mutate() != 0) {
		return 2;
	}
	if (first_order::verify_final() != 0) {
		return 3;
	}
	if (reverse_order::verify_final() != 0) {
		return 4;
	}
	return 0;
}
