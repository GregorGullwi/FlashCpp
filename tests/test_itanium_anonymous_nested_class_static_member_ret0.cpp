// Static data members of plain nested classes in unnamed namespaces must encode
// their published canonical Itanium owner chain (including 12_GLOBAL__N_1) and
// keep one translation-unit-local storage identity. Mixed native widths, a
// record payload, multiple nesting levels, named-scope and nested unnamed
// namespaces, a class-template owner, and a named-namespace control cover the
// declaration, definition, and address-use paths. Under FlashCpp's ELF frontend
// only, __asm__-named extern aliases pin the canonical symbol spellings at link
// time so compatibility names fail the source regression too; native clang/GCC
// omit those aliases because STB_LOCAL unnamed-namespace data cannot satisfy an
// external alias.
int* nested_tag_address();
long long* nested_wide_address();
short* deep_leaf_address();
const long long* nested_anon_address();
int* template_nested_tag_address();
int* control_address();

#if defined(__ELF__) && defined(__FLASHCPP__)
// FlashCpp-ELF symbol-level non-vacuity: each canonical Itanium symbol must
// resolve to the declaration's storage. Pre-fix compatibility spellings such as
// `Nested::Inner::tag` leave these externs undefined at link time, so the
// regression fails on the old mangler rather than passing only at runtime.
extern int nested_inner_tag_symbol __asm__("_ZN12_GLOBAL__N_16Nested5Inner3tagE");
extern long long nested_inner_wide_symbol __asm__("_ZN12_GLOBAL__N_16Nested5Inner4wideE");
extern short nested_leaf_tag_symbol __asm__("_ZN12_GLOBAL__N_16Nested5Inner4Leaf8leaf_tagE");
extern long long nested_anon_tag_symbol __asm__("_ZN12_GLOBAL__N_112_GLOBAL__N_19InnerAnon5Inner3tagE");
extern int nested_wrap_tag_symbol __asm__("_ZN12_GLOBAL__N_14WrapIxE5Inner3tagE");
extern int named_scope_nested_tag_symbol __asm__("_ZN5outer12_GLOBAL__N_116NamedScopeNested5Inner3tagE");
#endif

namespace {
struct Record {
	long long wide;
	short narrow;
};

struct Nested {
	static Record payload;
	struct Inner {
		static int tag;
		static long long wide;
		struct Leaf {
			static short leaf_tag;
		};
	};
};

namespace {
struct InnerAnon {
	struct Inner {
		static long long tag;
	};
};
}

template <class T>
struct Wrap {
	struct Inner {
		static int tag;
	};
};
}

namespace outer {
namespace {
struct NamedScopeNested {
	struct Inner {
		[[maybe_unused]] static constexpr int tag = 41;
	};
};
}
}

namespace named_control {
struct ControlCell {
	static int small;
};
int ControlCell::small = 99;
}

int* control_address() {
	return &named_control::ControlCell::small;
}

namespace {
Record Nested::payload = {17, 18};
int Nested::Inner::tag = 11;
long long Nested::Inner::wide = 22;
short Nested::Inner::Leaf::leaf_tag = 33;
long long InnerAnon::Inner::tag = 44;
template <class T>
int Wrap<T>::Inner::tag = 55;
}

int* nested_tag_address() {
	return &Nested::Inner::tag;
}

long long* nested_wide_address() {
	return &Nested::Inner::wide;
}

short* deep_leaf_address() {
	return &Nested::Inner::Leaf::leaf_tag;
}

const long long* nested_anon_address() {
	return &InnerAnon::Inner::tag;
}

int* template_nested_tag_address() {
	return &Wrap<long long>::Inner::tag;
}

int main() {
	if (*nested_tag_address() != 11 || *nested_wide_address() != 22) {
		return 1;
	}
	if (Nested::payload.wide != 17 || Nested::payload.narrow != 18 || *deep_leaf_address() != 33) {
		return 2;
	}
	if (*nested_anon_address() != 44) {
		return 3;
	}
	if (*control_address() != 99) {
		return 4;
	}
	if (nested_tag_address() == control_address() || nested_tag_address() == template_nested_tag_address()) {
		return 5;
	}
	*nested_tag_address() = 12;
	*template_nested_tag_address() = 56;
	if (Nested::Inner::tag != 12 || Wrap<long long>::Inner::tag != 56 || *control_address() != 99) {
		return 6;
	}
#if defined(__ELF__) && defined(__FLASHCPP__)
	if (&nested_inner_tag_symbol != &Nested::Inner::tag ||
		&nested_inner_wide_symbol != &Nested::Inner::wide ||
		&nested_leaf_tag_symbol != &Nested::Inner::Leaf::leaf_tag ||
		&nested_anon_tag_symbol != &InnerAnon::Inner::tag ||
		&nested_wrap_tag_symbol != &Wrap<long long>::Inner::tag ||
		named_scope_nested_tag_symbol != 41) {
		return 7;
	}
#endif
	return 0;
}
