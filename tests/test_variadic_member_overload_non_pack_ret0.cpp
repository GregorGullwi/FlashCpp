// A class-template owner with both a trailing function-parameter pack and a
// single non-pack overload must prefer the non-pack template for one argument;
// partial ordering makes it more specialized. A two-argument call still needs
// the pack, so the fix cannot simply prefer the non-pack spelling everywhere.
struct Small { char bytes[3]; };

template <class Owner>
struct Holder {
	template <class U>
	int pick(U) {
		return static_cast<int>(sizeof(Owner) + sizeof(U));
	}

	template <class... Args>
	int pick(Args...) {
		return static_cast<int>(sizeof(Owner) + sizeof...(Args));
	}
};

int main() {
	Holder<char> narrow;
	Holder<long long> wide;
	short small = 7;
	Small custom;
	if (narrow.pick(small) != 3) {
		return 1;
	}
	if (wide.pick(custom) != 11) {
		return 2;
	}
	if (narrow.pick(custom) != 4) {
		return 3;
	}
	if (wide.pick(small) != 10) {
		return 4;
	}
	if (narrow.pick(small, custom) != 3) {
		return 5;
	}
	if (wide.pick(1, 2.0) != 10) {
		return 6;
	}
	return 0;
}
