// A deleted `const D&` copy constructor beats a competing constructor template
// `template<class U> D(const U&)` on equal reference-binding conversion
// sequences ([over.match.best]/2.4), including for prvalue and xvalue `D`
// arguments that bind directly to `const D&` ([dcl.init.ref], [over.ics.ref]).
// A non-deleted constructor with a better reference binding still vetoes the
// deleted match ([over.ics.rank]/3.2.3), and `D(D&)` cannot bind an rvalue.

template<class T> struct DeletedConstRef {
	T value;
	DeletedConstRef() : value(0) {}
	DeletedConstRef(const DeletedConstRef&) = delete;
	template<class U> DeletedConstRef(const U&) : value(0) {}
};

struct DeletedConstRefPlain {
	short narrow;
	DeletedConstRefPlain() : narrow(0) {}
	DeletedConstRefPlain(const DeletedConstRefPlain&) = delete;
	template<class U> DeletedConstRefPlain(const U&) : narrow(0) {}
};

struct MixedWidths {
	short narrow;
	long long wide;
};

// A non-deleted rvalue-reference constructor has a better binding for rvalues.
struct BetterMoveWins {
	long long wide;
	BetterMoveWins() : wide(0) {}
	BetterMoveWins(const BetterMoveWins&) = delete;
	BetterMoveWins(BetterMoveWins&&) : wide(0) {}
	template<class U> BetterMoveWins(const U&) : wide(0) {}
};

// A non-deleted non-const lvalue-reference constructor has a better binding for
// non-const lvalues but cannot bind prvalues or xvalues.
struct BetterLvalueWins {
	short narrow;
	BetterLvalueWins() : narrow(0) {}
	BetterLvalueWins(const BetterLvalueWins&) = delete;
	BetterLvalueWins(BetterLvalueWins&) : narrow(0) {}
	template<class U> BetterLvalueWins(const U&) : narrow(0) {}
};

// A forwarding constructor template deduces a better reference binding than
// the deleted `const D&` copy for prvalues, xvalues and non-const lvalues.
struct ForwardingTemplateWins {
	long long wide;
	ForwardingTemplateWins() : wide(0) {}
	ForwardingTemplateWins(const ForwardingTemplateWins&) = delete;
	template<class U> ForwardingTemplateWins(U&&) : wide(0) {}
};

// A deleted `const D&&` beats a defaulted `const D&` on rvalues (rvalue
// reference binding wins), but cannot bind an lvalue ([dcl.init.ref]/5).
struct DeletedConstRvalueRef {
	short narrow;
	DeletedConstRvalueRef() : narrow(0) {}
	DeletedConstRvalueRef(const DeletedConstRvalueRef&) = default;
	DeletedConstRvalueRef(const DeletedConstRvalueRef&&) = delete;
	template<class U> DeletedConstRvalueRef(const U&) : narrow(0) {}
};

static_assert(!__is_constructible(DeletedConstRefPlain, DeletedConstRefPlain));
static_assert(!__is_constructible(DeletedConstRefPlain, DeletedConstRefPlain&&));
static_assert(!__is_constructible(DeletedConstRefPlain, DeletedConstRefPlain&));
static_assert(!__is_constructible(DeletedConstRefPlain, const DeletedConstRefPlain&));
static_assert(!__is_constructible(DeletedConstRefPlain, const DeletedConstRefPlain&&));
static_assert(!__is_trivially_constructible(DeletedConstRefPlain, DeletedConstRefPlain));
static_assert(!__is_nothrow_constructible(DeletedConstRefPlain, DeletedConstRefPlain&&));

static_assert(!__is_constructible(DeletedConstRef<short>, DeletedConstRef<short>));
static_assert(!__is_constructible(DeletedConstRef<short>, DeletedConstRef<short>&&));
static_assert(!__is_constructible(DeletedConstRef<short>, DeletedConstRef<short>&));
static_assert(!__is_constructible(DeletedConstRef<long long>, DeletedConstRef<long long>));
static_assert(!__is_constructible(DeletedConstRef<long long>, DeletedConstRef<long long>&&));
static_assert(!__is_trivially_constructible(DeletedConstRef<long long>, DeletedConstRef<long long>));
static_assert(!__is_constructible(DeletedConstRef<MixedWidths>, DeletedConstRef<MixedWidths>));
static_assert(!__is_constructible(DeletedConstRef<MixedWidths>, DeletedConstRef<MixedWidths>&&));
static_assert(!__is_nothrow_constructible(DeletedConstRef<MixedWidths>, DeletedConstRef<MixedWidths>));

static_assert(__is_constructible(BetterMoveWins, BetterMoveWins));
static_assert(__is_constructible(BetterMoveWins, BetterMoveWins&&));
static_assert(!__is_constructible(BetterMoveWins, BetterMoveWins&));
static_assert(!__is_constructible(BetterMoveWins, const BetterMoveWins&));

static_assert(__is_constructible(BetterLvalueWins, BetterLvalueWins&));
static_assert(!__is_constructible(BetterLvalueWins, const BetterLvalueWins&));
static_assert(!__is_constructible(BetterLvalueWins, BetterLvalueWins));
static_assert(!__is_constructible(BetterLvalueWins, BetterLvalueWins&&));

static_assert(__is_constructible(ForwardingTemplateWins, ForwardingTemplateWins));
static_assert(__is_constructible(ForwardingTemplateWins, ForwardingTemplateWins&&));
static_assert(__is_constructible(ForwardingTemplateWins, ForwardingTemplateWins&));
static_assert(!__is_constructible(ForwardingTemplateWins, const ForwardingTemplateWins&));

static_assert(!__is_constructible(DeletedConstRvalueRef, DeletedConstRvalueRef));
static_assert(!__is_constructible(DeletedConstRvalueRef, DeletedConstRvalueRef&&));
static_assert(!__is_constructible(DeletedConstRvalueRef, const DeletedConstRvalueRef&&));
static_assert(__is_constructible(DeletedConstRvalueRef, DeletedConstRvalueRef&));
static_assert(__is_constructible(DeletedConstRvalueRef, const DeletedConstRvalueRef&));

int main() {
	const int failures =
		(__is_constructible(DeletedConstRefPlain, DeletedConstRefPlain) ? 1 : 0) +
		(__is_constructible(DeletedConstRefPlain, DeletedConstRefPlain&&) ? 1 : 0) +
		(__is_constructible(DeletedConstRefPlain, DeletedConstRefPlain&) ? 1 : 0) +
		(__is_constructible(DeletedConstRefPlain, const DeletedConstRefPlain&&) ? 1 : 0) +
		(__is_constructible(DeletedConstRef<short>, DeletedConstRef<short>) ? 1 : 0) +
		(__is_constructible(DeletedConstRef<short>, DeletedConstRef<short>&&) ? 1 : 0) +
		(__is_constructible(DeletedConstRef<long long>, DeletedConstRef<long long>) ? 1 : 0) +
		(__is_constructible(DeletedConstRef<MixedWidths>, DeletedConstRef<MixedWidths>&&) ? 1 : 0) +
		(__is_nothrow_constructible(DeletedConstRef<MixedWidths>, DeletedConstRef<MixedWidths>) ? 1 : 0) +
		(__is_constructible(BetterMoveWins, BetterMoveWins) ? 0 : 1) +
		(__is_constructible(BetterMoveWins, BetterMoveWins&&) ? 0 : 1) +
		(__is_constructible(BetterMoveWins, BetterMoveWins&) ? 1 : 0) +
		(__is_constructible(BetterLvalueWins, BetterLvalueWins&) ? 0 : 1) +
		(__is_constructible(BetterLvalueWins, const BetterLvalueWins&) ? 1 : 0) +
		(__is_constructible(BetterLvalueWins, BetterLvalueWins) ? 1 : 0) +
		(__is_constructible(ForwardingTemplateWins, ForwardingTemplateWins) ? 0 : 1) +
		(__is_constructible(ForwardingTemplateWins, ForwardingTemplateWins&&) ? 0 : 1) +
		(__is_constructible(ForwardingTemplateWins, ForwardingTemplateWins&) ? 0 : 1) +
		(__is_constructible(ForwardingTemplateWins, const ForwardingTemplateWins&) ? 1 : 0) +
		(__is_constructible(DeletedConstRvalueRef, DeletedConstRvalueRef) ? 1 : 0) +
		(__is_constructible(DeletedConstRvalueRef, DeletedConstRvalueRef&&) ? 1 : 0) +
		(__is_constructible(DeletedConstRvalueRef, const DeletedConstRvalueRef&&) ? 1 : 0) +
		(__is_constructible(DeletedConstRvalueRef, DeletedConstRvalueRef&) ? 0 : 1) +
		(__is_constructible(DeletedConstRvalueRef, const DeletedConstRvalueRef&) ? 0 : 1);
	return failures;
}
