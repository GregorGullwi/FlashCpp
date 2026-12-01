// A deep class-template chain keeps constrained member-template selection on a
// bounded native stack: each level evaluates and ranks the same two overloads,
// so a frame that grows with logical depth would overflow a normal stack.
template <class T>
concept AtLeastShort = sizeof(T) >= sizeof(short);

template <int Depth>
struct Chain {
	Chain<Depth - 1> previous;

	template <class T>
	int pick(T value) requires (sizeof(T) > 0) { return 1; }

	template <class T>
	long long pick(T* value) requires AtLeastShort<T> { return 2; }

	long long run() {
		long long* pointer = nullptr;
		int scalar = 3;
		char byte = 1;
		return previous.run() + pick(pointer) + pick(scalar) + pick(byte);
	}
};

template <>
struct Chain<0> {
	long long run() { return 0; }
};

int main() {
	Chain<24> chain{};
	return chain.run() == 24 * 4 ? 0 : 1;
}
