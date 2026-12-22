// A deleted copy constructor is selected by overload resolution over a viable
// constructor template on equal conversion sequences ([over.match.best]), so
// __is_constructible(D, const D&) is false for a class-template specialization
// even when the template could otherwise construct D from the same argument.
// The argument's class-template specialization must not fall back to the
// compatibility resolver, which ignores the deleted non-template candidate.

template<class T> struct IncompletePayload;

template<class T> struct DeletedNoexceptCopy {
	T* value;
	DeletedNoexceptCopy() : value(nullptr) {}
	DeletedNoexceptCopy(const DeletedNoexceptCopy&) noexcept = delete;
	DeletedNoexceptCopy(DeletedNoexceptCopy&&) noexcept = default;
	template<class U> DeletedNoexceptCopy(U&&) : value(nullptr) {}
};

// Reversed use/declaration order: the trait names a specialization before the
// payload type is defined.
static_assert(!__is_constructible(DeletedNoexceptCopy<IncompletePayload<int>>, const DeletedNoexceptCopy<IncompletePayload<int>>&));
static_assert(!__is_nothrow_constructible(DeletedNoexceptCopy<IncompletePayload<int>>, const DeletedNoexceptCopy<IncompletePayload<int>>&));
static_assert(!__is_trivially_constructible(DeletedNoexceptCopy<IncompletePayload<int>>, const DeletedNoexceptCopy<IncompletePayload<int>>&));

template<class T> struct IncompletePayload { T value; };

struct MixedWidths {
	short narrow;
	long long wide;
};

template<class T> struct CopyControl {
	T value;
	CopyControl() : value(0) {}
	template<class U> CopyControl(U&&) : value(0) {}
};

struct DeletedCopyFromSpecialization {
	DeletedCopyFromSpecialization() {}
	DeletedCopyFromSpecialization(const DeletedCopyFromSpecialization&) noexcept = delete;
	template<class U> DeletedCopyFromSpecialization(U&&) {}
};

static_assert(!__is_constructible(DeletedNoexceptCopy<short>, const DeletedNoexceptCopy<short>&));
static_assert(!__is_nothrow_constructible(DeletedNoexceptCopy<short>, const DeletedNoexceptCopy<short>&));
static_assert(!__is_trivially_constructible(DeletedNoexceptCopy<short>, const DeletedNoexceptCopy<short>&));
static_assert(!__is_constructible(DeletedNoexceptCopy<long long>, const DeletedNoexceptCopy<long long>&));
static_assert(!__is_nothrow_constructible(DeletedNoexceptCopy<long long>, const DeletedNoexceptCopy<long long>&));
static_assert(!__is_constructible(DeletedNoexceptCopy<MixedWidths>, const DeletedNoexceptCopy<MixedWidths>&));
static_assert(!__is_nothrow_constructible(DeletedNoexceptCopy<MixedWidths>, const DeletedNoexceptCopy<MixedWidths>&));

template<class T> struct NonConstDeletedCopy {
	T value;
	NonConstDeletedCopy() : value(0) {}
	NonConstDeletedCopy(NonConstDeletedCopy&) noexcept = delete;
	NonConstDeletedCopy(const NonConstDeletedCopy&) = default;
	template<class U> NonConstDeletedCopy(U&&) : value(0) {}
};

static_assert(!__is_constructible(NonConstDeletedCopy<short>, NonConstDeletedCopy<short>&));
static_assert(!__is_nothrow_constructible(NonConstDeletedCopy<long long>, NonConstDeletedCopy<long long>&));
static_assert(__is_constructible(NonConstDeletedCopy<short>, const NonConstDeletedCopy<short>&));

// A deleted move is selected over the forwarding template on an rvalue of the
// same specialization, while a defaulted const copy still accepts const lvalues.
template<class T> struct DeletedNoexceptMove {
	T value;
	DeletedNoexceptMove() : value(0) {}
	DeletedNoexceptMove(const DeletedNoexceptMove&) = default;
	DeletedNoexceptMove(DeletedNoexceptMove&&) noexcept = delete;
	template<class U> DeletedNoexceptMove(U&&) : value(0) {}
};

static_assert(!__is_constructible(DeletedNoexceptMove<short>, DeletedNoexceptMove<short>&&));
static_assert(!__is_nothrow_constructible(DeletedNoexceptMove<short>, DeletedNoexceptMove<short>&&));
static_assert(__is_constructible(DeletedNoexceptMove<short>, const DeletedNoexceptMove<short>&));

// A defaulted move still accepts an rvalue of the specialization.
static_assert(__is_constructible(DeletedNoexceptCopy<short>, DeletedNoexceptCopy<short>&&));
static_assert(__is_nothrow_constructible(DeletedNoexceptCopy<short>, DeletedNoexceptCopy<short>&&));

// A deleted const copy loses to the forwarding template on a non-const lvalue,
// and a const reference to a different specialization is not a deleted-wins shape.
static_assert(__is_constructible(DeletedNoexceptCopy<short>, DeletedNoexceptCopy<short>&));
static_assert(__is_constructible(DeletedNoexceptCopy<short>, const DeletedNoexceptCopy<long long>&));

// Without the deleted copy, the constructor template makes const-lvalue
// construction well-formed. The template also accepts unrelated struct and
// specialization arguments when the deleted copy is not a better match.
static_assert(__is_constructible(CopyControl<short>, const CopyControl<short>&));
static_assert(__is_constructible(CopyControl<long long>, const CopyControl<long long>&));
static_assert(__is_constructible(DeletedNoexceptCopy<short>, const MixedWidths&));
static_assert(!__is_constructible(DeletedCopyFromSpecialization, const DeletedCopyFromSpecialization&));
static_assert(!__is_nothrow_constructible(DeletedCopyFromSpecialization, const DeletedCopyFromSpecialization&));
static_assert(__is_constructible(DeletedCopyFromSpecialization, const DeletedNoexceptCopy<short>&));
static_assert(__is_constructible(DeletedCopyFromSpecialization, const DeletedNoexceptCopy<long long>&));

int main() {
	const int failures =
		(__is_constructible(DeletedNoexceptCopy<short>, const DeletedNoexceptCopy<short>&) ? 1 : 0) +
		(__is_constructible(DeletedNoexceptCopy<long long>, const DeletedNoexceptCopy<long long>&) ? 1 : 0) +
		(__is_nothrow_constructible(DeletedNoexceptCopy<MixedWidths>, const DeletedNoexceptCopy<MixedWidths>&) ? 1 : 0) +
		(__is_constructible(DeletedNoexceptCopy<IncompletePayload<int>>, const DeletedNoexceptCopy<IncompletePayload<int>>&) ? 1 : 0) +
		(__is_constructible(DeletedCopyFromSpecialization, const DeletedCopyFromSpecialization&) ? 1 : 0) +
		(__is_constructible(NonConstDeletedCopy<short>, NonConstDeletedCopy<short>&) ? 1 : 0) +
		(__is_constructible(DeletedNoexceptMove<short>, DeletedNoexceptMove<short>&&) ? 1 : 0) +
		(__is_constructible(DeletedNoexceptCopy<short>, DeletedNoexceptCopy<short>&) ? 0 : 1) +
		(__is_constructible(DeletedNoexceptCopy<short>, const DeletedNoexceptCopy<long long>&) ? 0 : 1) +
		(__is_constructible(CopyControl<short>, const CopyControl<short>&) ? 0 : 1);
	return failures;
}
