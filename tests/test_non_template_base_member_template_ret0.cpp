// A non-template base has no published class-template primary TemplateDeclId, so
// the concrete-base identity branch deliberately fails closed for it. That shape
// is still supported by the earlier simple-name lookup: `PlainBase::Inner` is
// anchored on the non-template class's published EntityId through the identity
// chain, with no unqualified spelling, `$hash` stripping or flattened TypeIndex
// as the deciding key. This test pins that supported set so a future cleanup of
// the concrete-base branch cannot silently drop it.
//
// Scope: same-named non-template bases in different namespaces still collide in
// the generated `Inner$hash` type-map row, which is a separate pre-existing
// generated-name handoff and is not covered here.
struct WideNonTemplateBaseMember {
	long long big;
	unsigned short small;
};

struct PlainBase {
	template <class U>
	struct Inner {
		static constexpr int tag = 100 + static_cast<int>(sizeof(U));
	};
};

template <class T>
struct Derived : PlainBase {
	static constexpr int value = Derived<T>::template Inner<int>::tag;
	static constexpr int wide = Derived<T>::template Inner<WideNonTemplateBaseMember>::tag;
	static constexpr int pointer = Derived<T>::template Inner<int*>::tag;
};

constexpr int char_value = Derived<char>::value;
constexpr int char_wide = Derived<char>::wide;
constexpr int char_pointer = Derived<char>::pointer;
constexpr int wide_owner_value = Derived<long long>::value;
constexpr int pointer_owner_value = Derived<int*>::value;

static_assert(char_value == 104 && char_wide == 116 && char_pointer == 108);
static_assert(wide_owner_value == 104 && pointer_owner_value == 104);

int main() {
	if (char_value != 104 || char_wide != 116 || char_pointer != 108) {
		return 1;
	}
	if (wide_owner_value != 104 || pointer_owner_value != 104) {
		return 2;
	}
	return 0;
}
