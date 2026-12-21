// COFF anonymous-namespace data must use canonical MSVC decoration with a
// published translation-unit identity and local binding, not the old `::name`
// compatibility spelling. The same stored object is observed through direct
// names and accessors, and same-spelled global data stays separate. Mixed
// native widths, a record, a nested unnamed namespace, a named namespace that
// contains an unnamed namespace, and variable templates cover the encoders.
namespace {
struct Record {
	long long wide;
	short narrow;
};

int scalar = 11;
long long wide_scalar = 22;
Record record = {33, 44};
template <class T>
T payload = T{};

namespace {
int nested_scalar = 55;
}

int* scalar_address() {
	return &scalar;
}

int scalar_value() {
	return scalar;
}

long long wide_scalar_value() {
	return wide_scalar;
}

Record* record_address() {
	return &record;
}

int* payload_int_address() {
	return &payload<int>;
}

long long* payload_wide_address() {
	return &payload<long long>;
}

int* nested_address() {
	return &nested_scalar;
}
}

namespace outer {
namespace {
int inside_named = 66;

int* inside_named_address() {
	return &inside_named;
}
}
}

// The same spelling in a named namespace keeps the fixture valid C++: an
// unnamed namespace introduces a using-directive, so a global `scalar` here
// would make the unqualified uses above ambiguous in Clang and MSVC.
namespace global_data {
int scalar = 77;
}

int* global_scalar_address() {
	return &global_data::scalar;
}

int global_scalar_value() {
	return global_data::scalar;
}

int main() {
	if (scalar_address() == global_scalar_address()) {
		return 1;
	}
	if (scalar_value() != 11 || global_scalar_value() != 77) {
		return 2;
	}
	if (wide_scalar_value() != 22) {
		return 3;
	}
	if (record_address()->wide != 33 || record_address()->narrow != 44) {
		return 4;
	}
	if (*payload_int_address() != 0 || *payload_wide_address() != 0) {
		return 5;
	}
	if (*nested_address() != 55) {
		return 6;
	}
	if (*outer::inside_named_address() != 66) {
		return 7;
	}
	return 0;
}
