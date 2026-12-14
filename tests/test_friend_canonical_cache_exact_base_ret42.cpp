template<class T> struct Reader;

class Secret {
	short data;
	friend struct Reader<long>;
public:
	Secret(short value) : data(value) {}
};

template<auto N> struct Offset {
	static constexpr int value = 0;
};

template<> struct Offset<9L> {
	static constexpr int value = 12;
};

template<class T> struct Source {
	static constexpr T value = 9;
};

template<class T> struct Reader : Offset<Source<T>::value> {
	int read(Secret& source) {
		return source.data;
	}
};

int main() {
	Secret source{30};
	Reader<long> first;
	return first.read(source) + Reader<long>::value;
}
