template <class Signature>
struct Select {
	static constexpr int value = 0;
};

template <class R, class... T>
struct Select<R (*)(T&...)> {
	static constexpr int value = 1;
};

template <class R, class... T>
struct Select<R (*)(T*...)> {
	static constexpr int value = 2;
};

int main() {
	return Select<long long (*)()>::value;
}
