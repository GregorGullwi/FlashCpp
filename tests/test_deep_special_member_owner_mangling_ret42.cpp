template<class T>
struct Frame {
	int value;
	Frame() : value(21) {}
	Frame& operator=(const Frame& other) {
		value = other.value + 21;
		return *this;
	}
};

#define WRAP_FOUR(previous, name) \
	using name##A = Frame<previous>; \
	using name##B = Frame<name##A>; \
	using name##C = Frame<name##B>; \
	using name = Frame<name##C>;

#define WRAP_SIXTEEN(previous, name) \
	WRAP_FOUR(previous, name##First) \
	WRAP_FOUR(name##First, name##Second) \
	WRAP_FOUR(name##Second, name##Third) \
	WRAP_FOUR(name##Third, name)

WRAP_SIXTEEN(int, Depth16)
WRAP_SIXTEEN(Depth16, Depth32)
WRAP_SIXTEEN(Depth32, Depth48)
WRAP_SIXTEEN(Depth48, Depth64)
WRAP_SIXTEEN(Depth64, Depth80)
WRAP_SIXTEEN(Depth80, Depth96)

int main() {
	Depth96 first;
	Depth96 second;
	second = first;
	return second.value;
}
