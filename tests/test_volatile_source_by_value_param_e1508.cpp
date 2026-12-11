// Passing a volatile lvalue to a by-value parameter needs a constructor that
// binds volatile; the implicit copy constructor cannot.
template <typename T>
struct Box {
	T value;

	Box(T v) : value(v) {}
};

void take(Box<long long> value) {
	(void)value;
}

int main() {
	volatile Box<long long> source(7LL);
	take(source);
	return 0;
}
