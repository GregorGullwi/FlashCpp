// The member-template operator gap must be fixed for binary operators generally,
// not only operator+. A different operator spelling with mixed native widths and
// a struct result guards the shared lookup and call-binding path.
struct MinusPayload {
	short small;
	long long wide;
};

template<class T>
struct DeltaBox {
	template<class V>
	V operator-(V rhs) const {
		return static_cast<V>(static_cast<unsigned long long>(rhs) - sizeof(T) - sizeof(V));
	}
};

template<class T>
struct PayloadDeltaBox {
	template<class V>
	MinusPayload operator-(V rhs) const {
		MinusPayload value{static_cast<short>(rhs) - static_cast<short>(sizeof(T)),
			static_cast<long long>(rhs) - static_cast<long long>(sizeof(T)) - static_cast<long long>(sizeof(V))};
		return value;
	}
};

int main() {
	DeltaBox<char> char_box;
	DeltaBox<long long> wide_box;
	PayloadDeltaBox<short> payload_box;
	unsigned char small_value = 20;
	long long wide_value = 30;

	if (char_box - small_value != 18) {
		return 1;
	}
	if (wide_box - wide_value != 14) {
		return 2;
	}
	MinusPayload payload = payload_box - wide_value;
	if (payload.small != 28) {
		return 3;
	}
	if (payload.wide != 20) {
		return 4;
	}
	return 0;
}
