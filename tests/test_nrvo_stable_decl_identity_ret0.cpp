// NRVO must stay tied to the named local declaration: a plain local, a local
// after a loop and branch, and a templated local use the hidden return slot,
// while a namespace-scope object of the same type stays a copy source instead
// of being mistaken for the returned local.

extern "C" int printf(const char*, ...);

static int copy_count = 0;
static int destructor_count = 0;

struct Large {
	long long value;
	long long extra;

	Large(int initial) : value(initial), extra(initial + 1) {}

	Large(const Large& other) : value(other.value), extra(other.extra) {
		++copy_count;
	}

	~Large() {
		++destructor_count;
	}
};

Large global_control(90);

Large make_plain(int initial) {
	Large local(initial);
	local.value += 1;
	return local;
}

Large make_with_loop_and_branch(int initial) {
	int accumulated = 0;
	for (int index = 0; index < 3; ++index) {
		accumulated += index;
	}
	if (accumulated == 3) {
		initial += 1;
	}
	Large local(initial);
	local.extra += accumulated;
	return local;
}

template <typename T> T make_templated(int initial) {
	T local(initial);
	local.value += 3;
	return local;
}

Large make_from_namespace() {
	Large result(global_control);
	return result;
}

int main() {
	Large plain = make_plain(10);
	if (plain.value != 11 || plain.extra != 11) {
		printf("plain=%lld,%lld\n", plain.value, plain.extra);
		return 1;
	}
	if (copy_count != 0 || destructor_count != 0) {
		printf("plain counts=%d,%d\n", copy_count, destructor_count);
		return 2;
	}

	Large looped = make_with_loop_and_branch(20);
	if (looped.value != 21 || looped.extra != 25) {
		printf("looped=%lld,%lld\n", looped.value, looped.extra);
		return 3;
	}
	if (copy_count != 0 || destructor_count != 0) {
		printf("looped counts=%d,%d\n", copy_count, destructor_count);
		return 4;
	}

	Large templated = make_templated<Large>(30);
	if (templated.value != 33 || templated.extra != 31) {
		printf("templated=%lld,%lld\n", templated.value, templated.extra);
		return 5;
	}
	if (copy_count != 0 || destructor_count != 0) {
		printf("templated counts=%d,%d\n", copy_count, destructor_count);
		return 6;
	}

	Large from_namespace = make_from_namespace();
	if (from_namespace.value != 90 || from_namespace.extra != 91) {
		printf("namespace=%lld,%lld\n", from_namespace.value, from_namespace.extra);
		return 7;
	}
	if (copy_count != 1 || destructor_count != 0) {
		printf("namespace counts=%d,%d\n", copy_count, destructor_count);
		return 8;
	}
	return 0;
}
