template <class T>
concept Small = sizeof(T) <= 4;

template <class T>
concept Large = sizeof(T) > 4;

template <class O>
struct H {
	template <class T>
	int pick(T) requires Small<T> { return 1; }

	template <class T>
	int pick(T) requires Large<T> { return 2; }
};

int main() {
	H<int> h;
	long long v = 1;
	return h.pick<long long>(v) == 2 ? 0 : 1;
}
