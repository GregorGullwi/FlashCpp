struct Three {
	template<class T> T operator+(T v) const { return static_cast<T>(v + 1); }
	template<class T> T operator-(T v) const { return static_cast<T>(v + 2); }
	template<class T> T operator*(T v) const { return static_cast<T>(v + 3); }
};

struct Cmp {
	template<class T> T operator<=>(T v) const { return static_cast<T>(v + 4); }
};

enum class Color { Red, Green };

struct MixedCmp {
	template<class T> T operator<=>(T v) const { return static_cast<T>(v + 10); }
	short operator<=>(short v) const { return static_cast<short>(v + 20); }
};

int main() {
	Three q;
	short s = 5;
	int plus = static_cast<int>(q + s);
	int minus = static_cast<int>(q - s);
	int spaceship = static_cast<int>(Cmp{} <=> s);
	const bool enum_ordered = (Color::Red <=> Color::Green) < 0;
	const short mixed = MixedCmp{} <=> static_cast<short>(1);
	if (plus != 6 || minus != 7 || spaceship != 9 || !enum_ordered || mixed != 21) {
		return 1;
	}
	return 0;
}
