#ifdef _WIN64
struct ThreeBytes {
	unsigned char first;
	unsigned char second;
	unsigned char third;
};

struct SixBytes {
	unsigned short first;
	unsigned short second;
	unsigned short third;
};

static int readThree(ThreeBytes value) {
	const int result = value.first + 2 * value.second + 3 * value.third;
	const ThreeBytes* address = &value;
	value.third = 0;
	return result + address->third;
}

static int readSix(int a, double b, int c, float d, SixBytes value, int e) {
	const int result = value.first + 2 * value.second + 3 * value.third;
	const SixBytes* address = &value;
	value.third = 0;
	return a + static_cast<int>(b) + c + static_cast<int>(d) + e + result + address->third;
}

struct Counter {
	int value;

	Counter(ThreeBytes first, ThreeBytes second) {
		first.third = 0;
		value = readThree(first) + readThree(second);
	}
};

struct Reader {
	virtual int read(ThreeBytes value) {
		return value.first;
	}
};

struct DerivedReader : Reader {
	int read(ThreeBytes value) override {
		return readThree(value);
	}
};

static int readVirtual(Reader& reader, ThreeBytes& value) {
	return reader.read(value);
}
#endif

int main() {
#ifdef _WIN64
	ThreeBytes three{3, 5, 7};
	if (readThree(three) != 34 || three.third != 7) {
		return 1;
	}
	int (*indirect)(ThreeBytes) = &readThree;
	if (indirect(three) != 34 || three.third != 7) {
		return 2;
	}
	SixBytes six{100, 200, 300};
	if (readSix(1, 2.0, 3, 4.0f, six, 5) != 1415 || six.third != 300) {
		return 3;
	}
	Counter counter(three, three);
	if (counter.value != 47 || three.third != 7) {
		return 4;
	}
	DerivedReader reader;
	if (readVirtual(reader, three) != 34 || three.third != 7) {
		return 5;
	}
	if (readThree(static_cast<ThreeBytes&&>(three)) != 34 || three.third != 7) {
		return 6;
	}
#endif
	return 0;
}
