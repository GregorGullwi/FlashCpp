// A qualified explicit call whose converted arguments rank equally for two
// overloads has no determinate partial ordering. It must fail closed with the
// ambiguity diagnostic instead of picking a body by declaration order.
struct Host {
	template <class U>
	static int convert(int) {
		return 0;
	}

	template <class U>
	static int convert(long long) {
		return 1;
	}
};

template <class T>
int run() {
	return Host::template convert<T>(static_cast<long>(7));
}

int main() {
	return run<short>();
}
