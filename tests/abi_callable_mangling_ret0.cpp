// Callable ABI regression: ordered callables and structured signatures must
// carry their owner, qualifier, noexcept, and mixed-width parameter identity
// through to the emitted symbol. The companion shell corpus asserts the exact
// clang-matching _Z spellings byte-for-byte; this test checks that the same
// shapes still execute correctly after linking against clang++ objects.
namespace abi_callable {
struct Owner {
	int small;
	long long wide;

	int method(short value) const {
		return small + value;
	}
};

long long mix(long long a, unsigned short b, double c) noexcept {
	return a + b + static_cast<long long>(c);
}

int uniform(int value) {
	return value + 1;
}

int nested(int (*callback)(int), short value) {
	return callback(value);
}
}

int check_function() {
	return abi_callable::nested(abi_callable::uniform, 6) == 7 ? 0 : 1;
}

int check_reference(int (&callback)(int), short value) {
	return callback(value) == value + 1 ? 0 : 1;
}

int check_noexcept(long long (*callback)(long long, unsigned short, double) noexcept) {
	return callback(100LL, 7, 2.0) == 109 ? 0 : 1;
}

int check_object(int abi_callable::Owner::*member, const abi_callable::Owner& owner) {
	return owner.*member == 4 ? 0 : 1;
}

int check_member(int (abi_callable::Owner::*method)(short) const, const abi_callable::Owner& owner) {
	return (owner.*method)(3) == 7 ? 0 : 1;
}

int main() {
	abi_callable::Owner owner{4, 9};
	int failures = 0;
	failures += check_function();
	failures += check_reference(abi_callable::uniform, 10);
	failures += check_noexcept(abi_callable::mix);
	failures += check_object(&abi_callable::Owner::small, owner);
	failures += check_member(&abi_callable::Owner::method, owner);
	return failures;
}
