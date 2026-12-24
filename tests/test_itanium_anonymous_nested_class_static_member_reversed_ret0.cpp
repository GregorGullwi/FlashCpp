// Reversed declaration/use order for static data members of plain nested
// classes in unnamed namespaces, plus same-spelled owners in distinct named
// scopes. Accessors are declared before their owners and defined afterwards,
// and out-of-line definitions follow the address-taking uses. Under FlashCpp's
// ELF frontend only, __asm__-named extern aliases pin the canonical symbol
// spellings at link time so compatibility names fail the source regression too;
// native clang/GCC omit those aliases because STB_LOCAL unnamed-namespace data
// cannot satisfy an external alias.
int* nested_tag_address();
long long* nested_wide_address();
short* nested_leaf_address();
const int* alpha_small_address();
const short* beta_small_address();
int* control_address();

#if defined(__ELF__) && defined(__FLASHCPP__)
// FlashCpp-ELF symbol-level non-vacuity: reversed declaration/use order still
// emits the canonical Itanium owner chain for every nested-class data symbol.
extern int reversed_nested_tag_symbol __asm__("_ZN12_GLOBAL__N_16Nested5Inner3tagE");
extern long long reversed_nested_wide_symbol __asm__("_ZN12_GLOBAL__N_16Nested5Inner4wideE");
extern short reversed_nested_leaf_symbol __asm__("_ZN12_GLOBAL__N_16Nested5Inner4Leaf8leaf_tagE");
extern int alpha_small_symbol __asm__("_ZN5alpha12_GLOBAL__N_14Cell5smallE");
extern long long alpha_wide_symbol __asm__("_ZN5alpha12_GLOBAL__N_14Cell4wideE");
extern short alpha_inner_tag_symbol __asm__("_ZN5alpha12_GLOBAL__N_14Cell5Inner3tagE");
extern short beta_small_symbol __asm__("_ZN4beta12_GLOBAL__N_14Cell5smallE");
#endif

namespace alpha {
namespace {
struct Cell {
	static constexpr int small = 11;
	static constexpr long long wide = 22;
	struct Inner {
		[[maybe_unused]] static constexpr short tag = 33;
	};
};
}
}

namespace beta {
namespace {
struct Cell {
	static constexpr short small = 44;
};
}
}

namespace {
struct Payload {
	long long wide;
	short narrow;
};

struct Nested {
	static Payload payload;
	struct Inner {
		static int tag;
		static long long wide;
		struct Leaf {
			static short leaf_tag;
		};
	};
};

int* read_nested_tag() {
	return &Nested::Inner::tag;
}

long long* read_nested_wide() {
	return &Nested::Inner::wide;
}

short* read_nested_leaf() {
	return &Nested::Inner::Leaf::leaf_tag;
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
Payload Nested::payload = {66, 77};
int Nested::Inner::tag = 55;
long long Nested::Inner::wide = 88;
short Nested::Inner::Leaf::leaf_tag = 12;
}

int* nested_tag_address() {
	return read_nested_tag();
}

long long* nested_wide_address() {
	return read_nested_wide();
}

short* nested_leaf_address() {
	return read_nested_leaf();
}

const int* alpha_small_address() {
	return &alpha::Cell::small;
}

const short* beta_small_address() {
	return &beta::Cell::small;
}

int main() {
	if (*nested_tag_address() != 55 || *nested_wide_address() != 88 || *nested_leaf_address() != 12) {
		return 1;
	}
	if (Nested::payload.wide != 66 || Nested::payload.narrow != 77) {
		return 2;
	}
	if (*alpha_small_address() != 11 || alpha::Cell::wide != 22 || *beta_small_address() != 44) {
		return 3;
	}
	if (*control_address() != 99) {
		return 4;
	}
	if (nested_tag_address() == control_address() || nested_tag_address() == alpha_small_address()) {
		return 5;
	}
	*nested_tag_address() = 56;
	if (Nested::Inner::tag != 56 || Nested::Inner::wide != 88 || *control_address() != 99) {
		return 6;
	}
#if defined(__ELF__) && defined(__FLASHCPP__)
	if (&reversed_nested_tag_symbol != &Nested::Inner::tag ||
		&reversed_nested_wide_symbol != &Nested::Inner::wide ||
		&reversed_nested_leaf_symbol != &Nested::Inner::Leaf::leaf_tag ||
		&alpha_small_symbol != &alpha::Cell::small ||
		alpha_wide_symbol != 22 ||
		alpha_inner_tag_symbol != 33 ||
		beta_small_symbol != 44) {
		return 7;
	}
#endif
	return 0;
}
