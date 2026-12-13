// Macro and template substitution copy declarator tokens. NRVO eligibility
// must follow the normalized body's statement order and resolved declaration,
// not token file/line/column ordering from the spelling site.

#define NRVO_ALTERNATE_RETURN(value) return Box<unsigned short>(static_cast<unsigned short>(value))
#define NRVO_DECLARE_AND_RETURN(name, value) \
	Box<unsigned short> name(static_cast<unsigned short>(value)); \
	return name

extern "C" int printf(const char*, ...);

static int destructor_count = 0;

template <typename T> struct Box {
	T value;
	long long padding;

	Box(T initial) : value(initial), padding(static_cast<long long>(initial)) {}
	Box(const Box&) = delete;
	~Box() {
		++destructor_count;
	}
};

template <typename T> Box<T> macroAlternateExit(bool alternate) {
	if (alternate) {
		NRVO_ALTERNATE_RETURN(9);
	}
	Box<T> local(static_cast<T>(21));
	return local;
}

template <typename T> Box<T> macroDeclaredLocal() {
	NRVO_DECLARE_AND_RETURN(local, 21);
}

int main() {
	{
		Box<unsigned short> direct = macroAlternateExit<unsigned short>(false);
		if (direct.value != 21 || direct.padding != 21LL) {
			printf("direct=%u,%lld\n", direct.value, direct.padding);
			return 1;
		}
		if (destructor_count != 0) {
			printf("direct counts=%d\n", destructor_count);
			return 2;
		}
	}
	if (destructor_count != 1) {
		return 3;
	}

	destructor_count = 0;
	{
		Box<unsigned short> alternate = macroAlternateExit<unsigned short>(true);
		if (alternate.value != 9 || alternate.padding != 9LL) {
			return 4;
		}
		// The earlier return is outside the candidate's slot; no copy ctor exists.
		if (destructor_count != 0) {
			printf("alternate counts=%d\n", destructor_count);
			return 5;
		}
	}
	if (destructor_count != 1) {
		return 6;
	}

	destructor_count = 0;
	{
		Box<unsigned short> from_macro = macroDeclaredLocal<unsigned short>();
		if (from_macro.value != 21 || from_macro.padding != 21LL) {
			return 7;
		}
		if (destructor_count != 0) {
			printf("macro counts=%d\n", destructor_count);
			return 8;
		}
	}
	return destructor_count == 1 ? 0 : 9;
}
