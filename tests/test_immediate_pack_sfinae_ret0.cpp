// A trailing return that expands a function call's argument pack is part of the
// immediate context: when a later template argument has no member type, the
// candidate must be removed and the variadic fallback selected instead.
template <class... Ts>
char consume(...);

struct Narrow {
	using member = short;
};

struct Good {
	using member = int;
};

struct Wide {
	using member = long long;
};

struct Bad { };

template <class... T>
auto detect(int) -> decltype(consume<T...>(static_cast<typename T::member>(0)...));

template <class... T>
long long detect(...);

int main() {
	if (sizeof(decltype(detect<Good>(0))) != 1) {
		return 1;
	}
	if (sizeof(decltype(detect<Good, Wide>(0))) != 1) {
		return 2;
	}
	if (sizeof(decltype(detect<Wide, Narrow>(0))) != 1) {
		return 3;
	}
	if (sizeof(decltype(detect<Good, Bad>(0))) != 8) {
		return 4;
	}
	if (sizeof(decltype(detect<Bad, Wide>(0))) != 8) {
		return 5;
	}
	if (sizeof(decltype(detect<Wide, Bad, Narrow>(0))) != 8) {
		return 6;
	}
	if (sizeof(decltype(detect<>(0))) != 1) {
		return 7;
	}
	return 0;
}
