template <class T>
concept Tiny = sizeof(T) == 1;

template <class T>
concept Huge = sizeof(T) == 16;

template <class Owner>
struct Holder {
	template <class T>
	int pick(T) requires Tiny<T> { return 1; }

	template <class T>
	int pick(T) requires Huge<T> { return 2; }
};

int main() {
	Holder<double> holder;
	return holder.pick(7);
}
