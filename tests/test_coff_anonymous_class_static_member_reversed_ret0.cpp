// Reversed declaration/use order for unnamed-namespace class static data, plus
// same-named owners in distinct scopes. Accessors are declared before their
// owners and defined afterwards, and each named scope has its own unnamed
// namespace with identically spelled classes and static members.
const int* alpha_small_address();
const long long* alpha_wide_address();
const short* beta_small_address();
const long long* delayed_box_address();
const long long* delayed_slot_address();

namespace alpha {
namespace {
struct Cell {
	static constexpr int small = 11;
	static constexpr long long wide = 22;
	template <class T>
	static constexpr T slot = T(33);
};
}
}

namespace beta {
namespace {
struct Cell {
	static constexpr short small = 44;
	template <class T>
	static constexpr T slot = T(55);
};
}
}

namespace {
template <class T>
struct Delayed {
	static constexpr T value = T(77);
	template <class U>
	static constexpr U slot = U(66);
};

const long long* read_delayed() {
	return &Delayed<long long>::value;
}

const long long* read_delayed_slot() {
	return &Delayed<long long>::slot<long long>;
}
}

const int* alpha_small_address() {
	return &alpha::Cell::small;
}

const long long* alpha_wide_address() {
	return &alpha::Cell::wide;
}

const short* beta_small_address() {
	return &beta::Cell::small;
}

const long long* delayed_box_address() {
	return read_delayed();
}

const long long* delayed_slot_address() {
	return read_delayed_slot();
}

int main() {
	if (*alpha_small_address() != 11 || *alpha_wide_address() != 22) {
		return 1;
	}
	if (*beta_small_address() != 44) {
		return 2;
	}
	if (*delayed_box_address() != 77 || *delayed_slot_address() != 66) {
		return 3;
	}
	if (alpha::Cell::slot<short> != 33 || beta::Cell::slot<short> != 55) {
		return 4;
	}
	if (static_cast<const void*>(alpha_small_address()) == static_cast<const void*>(beta_small_address())) {
		return 5;
	}
	if (static_cast<const void*>(alpha_small_address()) == static_cast<const void*>(delayed_box_address())) {
		return 6;
	}
	return 0;
}
