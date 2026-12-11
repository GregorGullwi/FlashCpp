// A first-declaration defaulted copy constructor is a user-declared candidate
// even though the compiler marks it implicit. Skipping it because a move
// constructor is deleted makes a well-formed lvalue brace-initialization look
// like an overload with no viable constructor.
template <typename T>
struct DefaultedCopyDeletedMove {
	T value;
	DefaultedCopyDeletedMove() : value(0) {}
	DefaultedCopyDeletedMove(const DefaultedCopyDeletedMove&) = default;
	DefaultedCopyDeletedMove(DefaultedCopyDeletedMove&&) = delete;
};

struct WideDefaultedCopyDeletedMove {
	unsigned long long wide;
	unsigned char narrow;
	WideDefaultedCopyDeletedMove() : wide(0), narrow(0) {}
	WideDefaultedCopyDeletedMove(const WideDefaultedCopyDeletedMove&) = default;
	WideDefaultedCopyDeletedMove(WideDefaultedCopyDeletedMove&&) = delete;
};

int main() {
	DefaultedCopyDeletedMove<int> scalar_source;
	DefaultedCopyDeletedMove<int> scalar_copy{scalar_source};
	DefaultedCopyDeletedMove<unsigned long long> wide_source;
	DefaultedCopyDeletedMove<unsigned long long> wide_copy{wide_source};
	WideDefaultedCopyDeletedMove struct_source;
	WideDefaultedCopyDeletedMove struct_copy{struct_source};
	DefaultedCopyDeletedMove<unsigned short> const_source;
	const DefaultedCopyDeletedMove<unsigned short>& const_ref = const_source;
	DefaultedCopyDeletedMove<unsigned short> const_copy{const_ref};
	return scalar_copy.value == 0 && wide_copy.value == 0 && struct_copy.wide == 0 &&
		struct_copy.narrow == 0 && const_copy.value == 0 ? 0 : 1;
}
