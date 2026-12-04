// Class-template specializations in function signatures must carry their full
// Itanium template-argument identity into the emitted symbol. The companion
// shell corpus asserts the exact clang-matching _Z spellings byte-for-byte;
// this test exercises the same shapes at runtime after a normal build.
namespace abi {
template<class T> struct Box {
	T value;
};

template<class T, class U> struct Pair {
	T first;
	U second;
};

template<class T> using Alias = Box<T>;

struct Owner {
	char small;
	long long wide;

	int method(Box<short> argument) const {
		return static_cast<int>(small) + argument.value;
	}
};

long long sums(Box<long long> wide, Pair<unsigned char, long> mixed) {
	return wide.value + mixed.first + mixed.second;
}

int nested(Box<Pair<char, double>> nested_box) {
	return nested_box.value.first + static_cast<int>(nested_box.value.second);
}

int via_alias(Alias<long> aliased) {
	return static_cast<int>(aliased.value);
}

int repeated(Box<int> first, Box<int> second) {
	return first.value + second.value;
}

int pointer(Box<unsigned short>* box) {
	return box->value;
}

int through_member(const Owner& owner, Box<short> argument) {
	return owner.method(argument);
}
}

int main() {
	abi::Owner owner{4, 9};
	abi::Box<int> small{2};
	abi::Box<int> other{5};
	abi::Box<short> narrow{3};
	abi::Box<unsigned short> unshortened{6};
	abi::Box<long long> wide{100LL};
	abi::Box<abi::Pair<char, double>> nested_box{{7, 8.0}};
	abi::Pair<unsigned char, long> mixed{9, 11L};
	abi::Alias<long> aliased{10L};
	int failures = 0;
	failures += abi::sums(wide, mixed) != 120LL;
	failures += abi::nested(nested_box) != 15;
	failures += abi::via_alias(aliased) != 10;
	failures += abi::repeated(small, other) != 7;
	failures += abi::pointer(&unshortened) != 6;
	failures += abi::through_member(owner, narrow) != 7;
	return failures;
}
