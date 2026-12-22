// Static data members of classes in unnamed namespaces must keep one storage
// identity per translation unit: their COFF data symbols encode the published
// ?A0x<tu-hash> owner component with translation-unit-local binding rather than
// a compatibility spelling. Mixed widths, a record, a nested class, a class
// template, a static member variable template, and a named-namespace control
// cover the owner-chain encoders.
int* cell_small_address();
long long* cell_wide_address();
short* nested_tag_address();
int* box_int_address();
double* box_double_address();
const long long* slot_wide_address();
const short* named_cell_address();
int* control_cell_address();

namespace {
struct Record {
	long long wide;
	short narrow;
};

struct Cell {
	static int small;
	static long long wide;
	static Record payload;
	template <class T>
	static constexpr T slot = T(7);
};

struct Nested {
	struct Inner {
		static short tag;
	};
};

template <class T>
struct Box {
	static T value;
};
}

namespace outer {
namespace {
struct Cell {
	static constexpr short inside_named = 88;
};
}
}

const short* named_cell_address() {
	return &outer::Cell::inside_named;
}

// A named namespace holds the same-spelled control owner so the unnamed
// namespace's implicit using-directive does not make unqualified names ambiguous.
namespace named_control {
struct ControlCell {
	static int small;
};
int ControlCell::small = 99;
}

int* control_cell_address() {
	return &named_control::ControlCell::small;
}

namespace {
int Cell::small = 11;
long long Cell::wide = 22;
Record Cell::payload = {33, 44};
short Nested::Inner::tag = 55;
template <class T>
T Box<T>::value = T{};
}

int* cell_small_address() {
	return &Cell::small;
}

long long* cell_wide_address() {
	return &Cell::wide;
}

short* nested_tag_address() {
	return &Nested::Inner::tag;
}

int* box_int_address() {
	return &Box<int>::value;
}

double* box_double_address() {
	return &Box<double>::value;
}

const long long* slot_wide_address() {
	return &Cell::slot<long long>;
}

int main() {
	if (*cell_small_address() != 11 || *cell_wide_address() != 22) {
		return 1;
	}
	if (Cell::payload.wide != 33 || Cell::payload.narrow != 44) {
		return 2;
	}
	if (*nested_tag_address() != 55 || *named_cell_address() != 88) {
		return 3;
	}
	if (*box_int_address() != 0 || *box_double_address() != 0.0) {
		return 4;
	}
	if (*slot_wide_address() != 7 || *control_cell_address() != 99) {
		return 5;
	}
	if (cell_small_address() == control_cell_address()) {
		return 6;
	}
	*cell_small_address() = 12;
	*box_int_address() = 13;
	if (Cell::small != 12 || Box<int>::value != 13 || named_control::ControlCell::small != 99) {
		return 7;
	}
	return 0;
}

