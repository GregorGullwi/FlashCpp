// Reversed declaration/use order for static data members of plain nested
// classes in unnamed namespaces, plus same-spelled owners in distinct named
// scopes. Accessors are declared before their owners and defined afterwards,
// and out-of-line definitions follow the address-taking uses.
int* nested_tag_address();
long long* nested_wide_address();
short* nested_leaf_address();
const int* alpha_small_address();
const short* beta_small_address();
int* control_address();

namespace alpha {
namespace {
struct Cell {
	static constexpr int small = 11;
	static constexpr long long wide = 22;
	struct Inner {
		static constexpr short tag = 33;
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
	return 0;
}
