// A class-template-owned member template operator[] must select and call its
// own instantiated body. Mixed native widths and a struct result keep an
// unrelated value or a wrong specialization from passing by accident.
struct SubscriptPayload {
	int small;
	long long wide;
};

template<class T>
struct WideBox {
	template<class V>
	V operator[](V index) const {
		return static_cast<V>(static_cast<unsigned long long>(index) + sizeof(T) + sizeof(V));
	}
};

template<class T>
struct PayloadBox {
	template<class V>
	SubscriptPayload operator[](V index) const {
		SubscriptPayload value{static_cast<int>(index) + static_cast<int>(sizeof(T)),
			static_cast<long long>(index) + static_cast<long long>(sizeof(T)) + static_cast<long long>(sizeof(V))};
		return value;
	}
};

int main() {
	WideBox<char> char_box;
	WideBox<long long> wide_box;
	PayloadBox<short> payload_box;
	unsigned char small_index = 2;
	long long wide_index = 3;

	if (char_box[small_index] != 4) {
		return 1;
	}
	if (wide_box[wide_index] != 19) {
		return 2;
	}
	SubscriptPayload payload = payload_box[wide_index];
	if (payload.small != 5) {
		return 3;
	}
	if (payload.wide != 13) {
		return 4;
	}
	return 0;
}
