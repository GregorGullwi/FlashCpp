// A class-template-owned inline member template operator+ must select and call
// its own instantiated body. Mixed native widths and a struct result keep an
// unrelated value or a wrong specialization from passing by accident.
struct PlusPayload {
	int small;
	long long wide;
};

template<class T>
struct WideBox {
	template<class V>
	V operator+(V rhs) const {
		return static_cast<V>(static_cast<unsigned long long>(rhs) + sizeof(T) + sizeof(V));
	}
};

template<class T>
struct PayloadBox {
	template<class V>
	PlusPayload operator+(V rhs) const {
		PlusPayload value{static_cast<int>(rhs) + static_cast<int>(sizeof(T)),
			static_cast<long long>(rhs) + static_cast<long long>(sizeof(T)) + static_cast<long long>(sizeof(V))};
		return value;
	}
};

int main() {
	WideBox<char> char_box;
	WideBox<long long> wide_box;
	PayloadBox<short> payload_box;
	unsigned char small_value = 2;
	long long wide_value = 3;

	if (char_box + small_value != 4) {
		return 1;
	}
	if (wide_box + wide_value != 19) {
		return 2;
	}
	PlusPayload payload = payload_box + wide_value;
	if (payload.small != 5) {
		return 3;
	}
	if (payload.wide != 13) {
		return 4;
	}
	return 0;
}
